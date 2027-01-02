# Build And Driver Architecture

Status: Current implementation. Local and pinned-Git dependencies,
deterministic workspaces, lockfiles, explicit dependency acquisition, and
consumer-approved native package build scripts are implemented.
[Rebuilding edited functions](#rebuilding-edited-functions) describes
incremental LLVM builds. See also the [whole-program cache](#whole-program-project-cache)
and [compiled interfaces](#executable-typed-separate-compilation-profile).
Source-package registries, SemVer resolution,
explicit add/fetch and deterministic publication are implemented behind a
backend-independent protocol; Gitea Generic Packages is the official bootstrap
backend.

The built-in `release` project's default configuration defines `NDEBUG`,
disabling source-defined `std::debug_assert` evaluation; `dev` leaves it
inactive. An explicit profile `defines` array replaces that profile default,
so `defines = []` deliberately keeps debug assertions enabled even in a
release profile. Refining other release fields preserves its default defines.
Direct compilation does not infer this switch from `-O`: use `-D NDEBUG` to
disable debug assertions independently of optimization. The resolved flags
remain shared by compiler, cache identity, metadata and LSP analysis. Ordinary
`std::assert` is never disabled by this flag.

GTI has one language compilation pipeline and two user entry modes:

```text
gti source.gti ...                 direct mode
gti build|check|run|test|install|clean|metadata project mode
                 \                /
                  gti_driver requests
                         -> Frontend
                         -> optimization
                         -> LoweredProgramBuilder
                         -> backend
                         -> native toolchain when required
```

## Four reuse systems

Classify reuse by the question it answers. Extend the existing owner before
introducing another store or a second set of invalidation rules.

| System | Question | Owner and scope |
| --- | --- | --- |
| [Separate compilation](#compiled-packages-with-a-source-interface) | What can another target import and link? | A library producer publishes a `.gtilib` (Rust `.rlib` role) with compiler metadata and any compiled objects. Its private build cache stays local. |
| Metadata-only compilation | What does a consumer need to check code without linking? | [Checking](#read-only-compiled-library-checking) can use a compatible bundle today. A standalone `.gtimeta` (Rust `.rmeta` role) would expose the same metadata without objects. GTI does not emit it yet. |
| [Incremental compilation](#rebuilding-edited-functions) | Which work survives an edit within this target? | The compiler can reuse function records, query results and [code generation units](#llvm-code-generation-units). These private caches are disposable. |
| [Build orchestration and caching](#whole-program-project-cache) | Which targets need rebuilding or relinking? | The driver checks input freshness, schedules dependencies and restores matching outputs. |

### Rules for reuse

- Give each fact one definition in its owning compiler phase. Source analysis,
  library imports, incremental records and LSP snapshots must agree on its
  meaning. Share the metadata schema across library and metadata-only builds.
- Validate inputs, compatibility and required verification evidence before
  skipping work. A package may still require source analysis. Recompute when
  evidence is missing or reject an unusable import if no fallback exists.
  Preserve borrow, lifetime and cleanup checks.
- Track what each consumer observed. If a private Glazier edit changes no
  facts Notes used, relinking should suffice. A changed borrow contract
  requires rechecking affected callers. Inlining and constant evaluation can
  depend on the body even when the signature stays the same.

### Reuse and the borrow check of RFC 0021

For pre-switch qualification, `GTI_REQUIRE_REGIONS=1` makes a full frontend
request require both the existing checks and a complete RFC 0021 judgment.
It checks the widest diagnostic program before executable trimming, including
otherwise unused constructors and constant instances. A gap in that lowering
is an error. The compiler keeps structural, publication and await checks in
force. A caller-store rejection retains its exact destination root and
retained loan alongside the rejecting body and instruction. This typed witness
distinguishes that rule from persistent-storage rejections with the same
diagnostic category; it grants no permission to accept the store. Native proof
transfer must account for the exact obligation, not filter a diagnostic code.
Verification retains encountered exact caller-store rejections and continues
the ordinary loan-state walk. It deduplicates worklist visits by operation,
destination and retained group, and preserves a later independent failure.
The body remains invalid and cannot acquire a verification receipt. This is
not a complete retention inventory: earlier failures can stop the walk, and
unresolved effects remain unresolved. A captured destination may have a symbol
root, so a witness alone never proves a formal-parameter relation.
Only the final lowering attempt contributes diagnostics. The editor
uses this path for full verification. Partial editor queries provide no
evidence that a program passed.

An internal opt-in, `FrontendOptions::retainNativeProof`, retains a private
`NativeRegionProof` only alongside required native checking. The frontend
issues it inside its own final lowering transaction, while the exact HIR and
semantic visitor remain alive. After reachable trimming and hidden-target
replacement it verifies MIR again and performs a fresh complete native check.
Retries and cancellation discard the candidate. Inspection callbacks still
run but make issuance unavailable because they expose mutable semantic state.
An uninstantiated generic declaration is not a missing executable instance;
every actual instance remains subject to complete checking.

The proof owns immutable source MIR and final relations, independently of the
public compatibility MIR and diagnostic reports. No caller-supplied provider,
validity flag, report, or fingerprint can issue it. Optimizer adoption compares
the entire mutable input with the certified source, even when compiler
validation is disabled, and shares source ownership while consuming the
existing working copy. Qualification artifact requests opt into this transfer.
The final accepted relation rows are written before freezing; later observation
reports cannot overwrite them. The lowered-program builder and immutable
admission both replay transformation claims from the retained source, even
when compiler validation is disabled or callers claim all prior checks passed.
The proof and rewrite records remain owned by the detached lowered program.

The off-by-default qualification switch `GTI_NATIVE_BORROW_CHECK=1` (or
`BorrowCheckOptions::enforce`) enables native admission for the exact
witnessed nonstatic caller-store rule, including retained text. It requires a
fresh complete native judgment, retained source authority and canonical optimizer replay.
The same private context can defer an overlap between exact direct binding
paths and a local loan with no parent or hidden dependencies. Fields, bases
and constant indices retain their physical storage root; ambiguous paths,
dereferences, accessors and persistent symbols do not qualify. Availability,
permissions, publication and unknown-effect checks remain mandatory, as do
all later state updates. Only the complete native judgment can authorize the
resulting program; a provisional graph alone cannot execute. Other legacy
rules remain active. Missing authority rejects instead of selecting a legacy path.
Replacing a stored view can still conservatively retain the previous owner's
borrow, including when every branch assigns a new live owner. Such safe
overwrite-then-release programs remain a known false rejection.
Native erasure preserves the input reference's lifetime and access. Read-only
restoration propagates the erased input's loans to every restored lifetime slot.
Until operation-scoped unknown lifetimes are implemented, mutable restoration
of a borrow-bearing type and shared restoration of a type with noncovariant
lifetime slots fail closed. These refusals also apply to uncalled generic
helpers in the checked graph. Scalar restoration and shared covariant reads
can obtain complete proof; retained reads must still end before owner mutation
or expiry. The native erasure project tests both executable behavior and
refusal with compiler validation disabled, and its unit tests require actual
frontend proof issuance without observation callbacks or ignored diagnostics.
The required safe reference-field and reference-capture restoration cases,
including the output-view case, remain switch prerequisites.
This does not switch the compiler default or complete the RFC acceptance gates.

Native reporting retains an owned observation of the actual checked graph
instead of installing a mutable semantic callback. The report and optional
MIR text come from the same widest graph; successful publication may share
the report allocation. Retries and cancellation discard observations. A
failed final native proof cannot leave an earlier accepted observation looking
like qualification. Reports remain diagnostic output and cannot issue proof
authority or overwrite certified rows.

The provisional verification context is private to the frontend transaction
or retained-proof replay. It passes explicitly through body lowering, endpoint
relowering, cleanup retries, whole-program verification and persistent storage
checks. It may defer only that caller-store obligation; structural, address,
storage and all other lifetime checks remain mandatory. Contextual checking
neither consumes nor publishes ordinary success receipts. The context alone
cannot authorize execution. Persistent-storage diagnostic collection uses the
same private context as verification, so a source borrow conflict stays a
source diagnostic. Diagnostic findings cannot publish an ordinary reusable
storage summary.

Compile-time-only instances can be absent from final executable MIR. Only a
successful structural and complete native judgment of the wider paired graph
can record supplemental coverage. That coverage is private to the current
semantic provider and uses exact declaration, owner, type and value arguments.
An omitted body, a different instance or provider, and a newly discovered
constant not in the snapshot remain unproven. Final issuance consumes the
coverage without retaining compile-time syntax MIR in the executable.

MIR also has an explicit native-proof-required admission marker. It records
an obligation, not a successful check. Ordinary whole-program, program-aware
body, loan and optimization-coherence verification reject it before receipt
lookup or caller verification hints. Optimization, frontend success and lowered
admission likewise require authority. Legacy staged encoding and the constant
execution of a bare `MirProgram` reject it rather than erase the requirement or
treat a trusted-staging flag as proof. Native qualification sets the marker
before lowering creates retaining snapshots. Constants and macros have an
admission path of their own: a native `StagedMirProgram` exists only after the
lifetime check accepted its MIR (see
[the borrow checker](borrow-checker.md#what-runs-during-compilation)). The
identity of a macro unit names that check. Such programs and proofs are not
stored, and the preamble cache key names the mode.

Qualification rechecks source-backed records. Executable/object keys,
build-script host input records, checked-library shortcuts and detached bundle
configurations distinguish ordinary, additive qualification and native
caller-store policies. Disabling the native switch cannot reuse a native
success receipt before ordinary analysis. For a detached library the bundle
configuration identifies the required checker, policy and rules version.
A comparison build cannot supply that bundle, even when its exported
functions have accepted rows. Every dependency needs the same producer
check. A qualified library publishes the relations of each accepted concrete
callable only after the driver applies its final warning policy. When a private
proof exists, its final rows are already frozen in the frontend's MIR; an
observation report cannot change them. Without the
required row, a call across the boundary remains unproved.

Both modes below and qualification use
`BorrowCheckOptions::needsFreshAnalysis()` to rule out an old executable, object or build
script as proof. For diagnostic replay, `GTI_REGION_PROOF=1` appends a
machine-readable hint to a region error without changing the verdict.
Reporting alone leaves normal checking in charge.

`GTI_REGION_CHECK=1` turns the check on, and `all` also lists accepted bodies.
The optional `callbacks` comparison reports how many global effect rows
remain unknown and how many callback obligations they carry in total.
A requirement inherited by two callers counts in both rows. This pass
reconstructs borrowers after inference settles, derives conditions at
invocation and propagates them through recursive calls. Its instruction
sites belong only to the inspected MIR generation. The comparison never
changes a verdict or supplies a saved judgment.
An empty value, `0` and `off` turn it off, and an unknown value is an error. A
body that the run doesn't judge has to be named, so **with the check on, nothing
saved is used**. A new cache or shortcut asks `BorrowCheckOptions::needsFreshAnalysis()` before it
takes an earlier result, and gets a test like
`tests/project/region_check_relinked_objects`: the second build judges the same
bodies as the first.

A symbolic type argument used only for its identity can retain nested
structure such as `Cell<T>&` without a concrete storage layout. The comparison
checker verifies the argument against the declaration's region scheme before
omitting it from callable slot classification. Types used for a receiver,
parameter, result or stored value still require their ordinary layout.
A missing nominal declaration leaves the check incomplete.

The comparison checker uses the caller’s numbered lifetime slots when a
call explicitly forwards a type parameter and recovers a typed pointer.
A raw borrow preserves each callable slot of the pointee, including repeated
bound occurrences. The owner still bounds the reference and mutable borrows
still require retention. Missing identity evidence leaves the ordinary
pointer recovery checks in force.

For a store through an overloaded subscript, MIR lowering and the comparison
checker use the same argument selection. The index evaluates under the
receiver reservation. The returned mutable reference protects the subsequent
store. A nested store within an index still contributes its entire evaluation
to the outer reservation.

Only an accepted body publishes a determined relation row. When an erased
callable's contract is uncertain, a provisional rejection can depend on tying
the receiver to an invocation's arguments. The comparison checker propagates
that uncertainty to affected callers, including callers of a function with a
missing callee definition. It checks the diagnostic again without the disputed
ties. Independent errors keep their own source paths. If none survive, the
body is unsupported. This diagnostic check cannot establish acceptance or
supply a relation row.

An artifact that is built from source alone is judged in the build's own
analysis (`BuildRegionCheck`), which must compile, print and save the same as
without the check. Constructors that nothing calls are lowered apart for it.
Those of the library are not: only `second` judges them, so a check of the
library itself has to use it.
Every other program gets a second analysis that uses nothing saved. The word
`second` asks for that one everywhere, to compare the two:
`scripts/debug/region_check_same_build.py --verdicts`.

| Earlier result | With the check on |
| --- | --- |
| Build cache, also when nothing changed | Not used |
| Checked results of a library | Not used |
| Objects of a library with unresolved names | Not used |
| GTI objects of a build that would only link again | Compiled again |
| Program of an unchanged build script | Compiled again |
| Frontend, unit and macro caches | The check comes first and makes its own analysis from the sources, without any cache |
| Package archive | Bodies are judged from the sources that every archive contains. The relations stored in it aren't read |
| Compiled standard library of the toolchain | The program still links it, so its objects and cache keys stay the same. It gets the second analysis, which takes no compiled body and judges the library's from their sources. A build with `records` needs a row for every body, and the archive has none: such a build has cache keys of its own, leaves the archive out and compiles the library from source |
| Target that a stopped build doesn't reach | Named as not reached |
| Build script where nothing compiles it: under `gti check`, and when a package library is built | Named as not judged |

Generic code that nothing instantiates has no body to judge. The report counts it
as `uninstantiated`, and `all` names each one. Rust would judge it once for every
use, so **a package that exports such code isn't proven by its own check**.

In the separate comparison of recorded relations (`records`), a direct GTI
call needs its body or a determined row matching the signature and all its
positions. This includes fully written lifetimes and signatures with no
lifetime positions. An empty set of relations can be a checked result.
An absent or incompatible row leaves the call unproven. A conflict that holds
for every possible callee still counts as a rejection. Foreign calls use
their declared contracts, and virtual calls use the checked interface contract.

`RegionRelations` also has an independent global-effect row. Its canonical
encoding distinguishes missing facts, a checked empty set, and conservative
read-all/write-all effects. Stable storage projections, callback-family link
obligations and global loan origins in result/mutable-input signature slots are
preserved separately. Instantiating an origin requires an explicit slot mapping;
a missing mapping cannot become an empty effect. An undetermined lifetime row
cannot carry global facts that its encoding would discard. An older relation row
without global facts remains missing, even for a closed signature. Symbolic native
and function-pointer dependencies survive even when a body has no local global
loan. Foreign-wide effects remain separate from accesses to GTI-owned storage;
checking them needs a validated storage-domain inventory. Unresolved family
markers or output acquisitions prevent family discharge. The `G3`
encoding preserves whether an output origin is precise or was widened to a
containing prefix. Projection and slot remapping preserve that distinction;
reborrowing from a widened origin cannot append a narrower suffix. Earlier `G1`
and `G2` records are rejected because they lack widening or family/domain facts.

For one verified source unit, `collectMirRegionConversions` records function
and lambda pointer formation, native callbacks and thread tasks, including
each scoped lane. Instruction sites are local to an authenticated body.
A declaration needs an independently resolved target in another unit.
Omitted bodies, unresolved targets or mismatched adapter tables leave the
contribution unknown. A known-empty contribution covers only the selected
MIR. Runtime and imported units still need their own inventories.

The `L1` link inventory format records each body’s signature digest and each
conversion’s owner, site, callback family and target unit and body. The codec
rejects duplicate or unordered keys, unknown owners, malformed identities and
inventories over 16 MiB. An empty inventory has an explicit encoding. Missing
evidence stays unknown. Decoding alone cannot establish that a unit is complete.

The `R1` record pairs that inventory with one checked effects row per owner,
including private bodies. Only a full recording pass can supply it. A partial
or later unsuccessful analysis invalidates the previous observations.
The package D format carries this optional record inside its checked section.
Format C retains its previous native eligibility and supplies no link evidence.
Detached objects lose the record if their native closure changes. Application
records (schema 21) retain it only when each source unit matches the full
producer in bytes, selected syntax, procedural input grammar and package
identity. This includes dependencies. An edit withholds the entire contribution.
These are observations of producer MIR. Final-link use still requires matching
the selected native bodies, rebuilt entry point, and runtime independently.

In records mode, native selection compares the full application's private
rows with the definitions observed immediately before LLVM machine emission.
A deleted or replaced function loses its owner identity. Unknown definitions,
aliases, assembly, missing startup coverage and unobserved objects leave gaps.
For partitioned applications each worker binds owners to its input bitcode
before renaming or optimization. The coordinator collects definitions by
object index and checks the ordered object digests against the artifact.
A cache hit lacks an owner record, so even one restored unit leaves the
comparison incomplete.
A selected package member carries its archive identity, native closure, exact
object digest and dependency identities independently of public symbol use.
Detached members require a matching closure after relocation. The driver
compares staged GTI files in native request order, including ordered operands.
This observation covers neither external inputs nor the runtime. It cannot
establish which definitions a linker retained or grant permission to build.

A fresh application can supply a generated startup row. The comparison checks
the verified startup schedule against actual calls and requires the target
judgments, including initialization and argument construction. It retains
callback obligations. Unproved target lifetime requirements or acquisitions,
C-thread boundaries, thread-local handling and cleanup or retirement of
program storage leave coverage incomplete. Terminal failure services belong
to the pending runtime inventory. Startup is never persisted as a source row.

The failure originator has a separate, comparison-only owner. Before LLVM
optimization, the emitter checks that the helper is local and every use is
a recorded call from a known owner with the original failure channel and
artifact operands. This relies on the lowering factories and the coordinator
preserving the operation until that check. Creating the helper leaves a
pending memory-service requirement on every object, even if optimization
removes the helper or the build restores an object. Neither the owner nor
the requirement supplies a checked body or permits link approval. Other
operations such as copying a failure channel need their own evidence.

The comparison-only `checkRegionGlobalLink` checks global loan obligations
against a closed set of units. Its caller must authenticate the rows, storage
domains and expected conversion sites independently, including private and
runtime bodies. Each site belongs to a body in a specific unit. Ordinary call
effects must already be transitively complete. A conversion adds a possible
target. If that target invokes the other family, its targets also contribute.
With two families a return edge adds no further targets. Missing evidence or
an acquisition through a converted target leaves the proof incomplete.
A satisfied result covers only global conflicts. The driver does not yet use
it to admit programs or authorize reuse.

The comparison helper `bodyGlobalCallbackObligations` replays the MIR call
map and verifies the original solution. It copies ambient loans and their
retirement points into a separate problem, then probes each callback boundary
with a write to each ambient root. Conflicts identify live origins, retaining
their precise places and exclusivity. The helper verifies this second solution
and checks that variable liveness is unchanged. It does not authorize a call.
The caller still has to establish stable site identities, callee summaries
and the correspondence between the MIR and the original problem.

The opt-in checker separates argument preparation from invocation. It keeps
prepared loans live through the call and observes callee effects after activation.
A consuming receiver borrows its fields using the caller's storage lifetimes
before transferring those loans to the callee's signature at invocation.
An identity reborrow that reaches its own source at issuance retains all other
origins. A cycle without an independent source or with a projected suffix
remains unsupported.

The opt-in check collects direct ambient accesses from its generated places and
solved loan holdings. Declaration metadata supplies mutability and thread-local
status; a body that only reads a declaration does not make it immutable. Dynamic
indexes and overlapping union/payload selectors widen before persistence.
Read-only global loans and relevant caller lifetimes are propagated for origin
observation even when no access can conflict, and the independent solution
verifier requires their holdings, including a caller source with no flow edges.
Type-derived destructor writer paths widen their synthesized suffix because it
does not carry overlapping-storage provenance.
A separate invocation graph reaches a fixed point over actual calls, construction,
cleanup and reached initializers. Merely converting a function is not an invocation:
sealed intrinsic definitions keep stateless pointer formation free of runtime
access effects. A scalar defined-failure detector does not itself read or write
ambient storage: the graph visits its explicit failure successor and cleanup.
Hosted containment ends the invocation after cleanup, without resuming its normal
continuation; the current embedding backend admits only infallible closures.
Sealed unknown-memory reads and writes retain their access modes; a read does
not imply a write. A loan-starting unknown read requires the MIR verifier's
complete readonly owner-witness shape before dropping its write barrier.
Missing, malformed and mutable witnesses retain both effects. Opaque runtime,
user-code and synchronization operations still conservatively read and write
ambient storage; raw-pointer destruction has no inferred receiver permission.
Place-bearing intrinsic operations retain their previous failure barrier until
holder-access coverage is established even with missing intrinsic scheme facts.
Each signature instantiation retains the same fresh slot mapping
used by its ordinary argument/result flows, including separate maps for repeated
calls of one callee. Generated provenance retains instruction points and access
loan authority. Separate acquisition targets map private result copies and writable
input slots to signature positions without changing ordinary lifetime inference.
Origin queries distinguish ordinary caller sources from explicit ambient sources,
retain widening through aliases, and leave missing source holdings unknown.
Each reference-load prefix is resolved through its preceding hops, so an ambient
carrier read is retained even when the final referent is caller-owned.
Canonical ambient-place interning uses fresh solver roots and widens mixed
selector kinds at their common prefix. It preserves disjoint outer fields, storage
roots and constant indices; ordinary reference flows retain the original loans.
The constraint helper interns direct ambient loans/accesses and known invocation
accesses as one set, preserving original origins separately from numeric selectors.
It gives mutable, thread-local and foreign loans distinct nonstatic source
lifetimes, leaves ordinary alias authority intact, and rejects incomplete facts
before mutation. Its independent solver checks cover disjoint targets, escapes
and exact activation authority. The opt-in program check refreshes the ambient
closure after lifetime inference settles, then revisits ambient borrowers and
any lifetime callers affected by their new requirements. Ordinary non-global
bodies do not get an extra solve. A need that a body has published stays
published, so direct, mutual and transitive-effect cycles cannot oscillate. At
the end every body is judged once more, and each row of effects is compared with
those of its callees (see [the borrow checker](borrow-checker.md)).
Complete local and invocation facts plus a
verified augmented solution discharge the mutable-global guard.
Cleanup output acquisition still needs its receiver mapping.
For a direct, safe C declaration with matching HIR and MIR and no borrowed
output, the row records foreign reads and writes plus a requirement to check
the linked native callback family. Callers inherit that requirement even
when the declaration takes no callback. An unresolved family still blocks
the global loan proof. Missing identities, omitted bodies, unsafe C calls
and missing output acquisition mappings leave the global row unknown. This includes global origins
reaching private result-lifetime copies or unnamed caller-owned regions, not only
numbered input positions. Runtime and virtual effects
retain conservative reads and writes. A virtual call with a borrowed result or
writable lifetime input also needs an acquisition contract, including a readonly
receiver with noncovariant inner storage; read/write-all alone
leaves its row unknown. Direct and transitive known accesses now constrain
mutable namespace, static-field and thread-local borrows at actual invocation
points. Mutable global receivers use the same two-phase reservation and exclusive
activation as local receivers, including the exact reserved loan authority.
Linked callback obligations and output acquisitions remain incomplete;
those bodies retain the conservative guard rather than an empty effect.

Only a successful build with `records` (optionally `all`) can save the
observed rows. Each row requires a unique match in both programs and an
accepted verdict with a verified solution. An ambiguous instance stays
unproven even if another body with the same name passed.
A cancelled build, suppressed diagnostics, an inspection gap
or an error disqualifies the result. `second`, `beside-errors` and
`past-refusals` can still print observations. Their comparison builds use a
separate cache key and never publish rows from the diagnostic analysis.

`records` also reports which derived class instances each callable
lifetime check consulted. A lookup that found no implementations still
counts. Each consumer records the lookup even when another body already
asked the same question. The checker captures these observations before
trying hypothetical lifetime changes for diagnostic suggestions.
The comparison resolves class identities in the
original analysis and compares the entire set of direct derived instances
in the destination. Missing or ambiguous identities and changed sets make
that observation incomplete. A partial build only describes its own
inventory. These observations grant no verdict and never authorize reuse.

A body that runs only while a constant is evaluated is judged like every other.
If it has no MIR, the report counts it as unsupported.

Erasing a reference keeps its loan and access mode. Restoring it connects the
erased lifetime to each lifetime in the result, so reads keep their owners
borrowed. The erased type cannot tell the checker how long a replacement
borrow must live. The checker reports a restoration as unsupported if mutable
access can replace a borrow, or if shared access reaches a lifetime slot
that is not covariant. This verdict appears in the comparison report and, under explicit native
qualification, prevents proof issuance.

Semantic lifetime schemes record both material storage and callable-signature
occurrences of a type parameter, including specialization patterns and nested
fields, bases and payloads. The experimental checker uses a positive signature
occurrence together with the absence of material storage to keep invocation
lifetimes fresh through a generic holder. Unused parameters and opaque uses do
not establish that property. Named outside lifetimes retain covariance or
contravariance; mutable paths retain invariance, and erased targets still have
to satisfy their signature and override contracts.
When reconstructing a specialized class from an erased type, the declaration
supplies its lifetime pattern. A callable result tied to the enclosing object
keeps that lifetime even with no arguments. An unwritten nullary result still
defaults to static. Each reconstruction freshens local binders independently.
A returned callable's bound signature slots need no ordinary input supplier;
this is decided after numbering, so generic or material occurrences that make
the slot an outside lifetime retain the supplier requirement.

Before comparing overrides, the checker verifies that receiver positions,
projected base positions and declared lifetime relations refer to numbered
slots in their own signatures or to static storage. A callable lifetime
bound at invocation has no ordinary receiver slot. If an override requires
that mapping or a base signature is unavailable, the checker reports
incomplete coverage and withholds the judgment.

Receiver evaluation keeps the place selected before the arguments. A staged
method receiver rooted in a local/reference binding or `this`, with only stable
fields or fixed-array elements after that root, is borrowed when the call
consumes it, after argument effects. Paths through retained references or owners
keep their earlier loans, and an argument still borrowed during the call can
conflict with the receiver. The same rule covers staged method receivers and
operator calls. Constraint generation follows CFG reverse postorder, so block
numbering cannot delay the definition of a receiver or a reserved argument
until after its use. Early receiver loans are retained across every argument
branch, including when that branch has a later block number than the call.

## Target Boundaries

Terminal status and diagnostic colour is CLI-only, not a manifest or build-cache
input. Use `gti build --color=always` to retain ANSI styling in captured output,
or `gti build --color=never` to disable it. Automatic terminal detection and
`NO_COLOR` handling are described in [Diagnostics](diagnostics.md#terminal-colour).
For `gti run`, build status remains on stderr and the program's stdout is left
unchanged. Parallel `build --all` preserves both coloured child diagnostics and
their aggregated counts without adding presentation policy to driver requests.
For `gti test`, build/run progress is cyan, passed labels/counts are green, and
failed labels/counts are red. Test-runner status stays on stderr; test-program
stdout and stderr remain inherited and are never restyled or filtered. The
same `auto`, `always`, `never`, and `NO_COLOR` policy applies to test output.
Parallel build target-failure labels are red under that policy as well.

An explicit `run/test --color` choice is passed only to the executed program as
a `GTI_COLOR` environment override, using the existing process invocation API.
The runtime applies it to panic/checked-failure reports, not arbitrary program
text. With no explicit choice, the child's environment and automatic stderr
detection remain authoritative. This includes `run --no-build`; no colour
choice enters a compilation request, manifest, executable or cache key.

- `gti_compiler` contains reusable frontend, IR, optimizer, backend contracts,
  and compiler-owned language queries. It does not depend on manifests, TOML,
  native processes, or project output policy.
- `gti_cpp_backend` contains the compiled C++ emitter and consumes the immutable
  compiler-owned `LoweredProgram` contract plus explicit C++ standard policy.
  It depends on `gti_compiler`; the LSP never invokes it.
- `gti_llvm_backend` is an independent `LoweredProgram` consumer. Its public
  interface is LLVM-free; its private implementation owns LLVM IR/native
  code-generation libraries and host initialization. Its implemented native profile and fail-closed admission are documented in
  [Backend](backend.md#llvm-coverage-and-admission).
- `gti_project_services` owns the shared analysis configuration, read-only project
  facts, manifest/dependency/registry services and native argument policy. It
  links the compiler and small runtime transport support, without LLVM codegen,
  the C++ emitter or bindgen. The driver and LSP consume this same implementation.
- `gti_macro_host` owns the [native macro engine](backend.md#native-procedural-macro-worker):
  emission and linking of macro libraries, the worker process and saved records.
  It links the LLVM backend, not the build driver or bindgen. The driver and
  LSP choose the engine through its one entry point.
- `gti_driver` in `include/gti/driver/` and `src/driver/` owns immutable
  compilation/build requests, resources, manifests, project plans, artifacts,
  native command construction, and process execution.
- `src/cli/` owns argument routing, diagnostics/output presentation, and exit
  status. It constructs driver requests rather than reimplementing compilation.
- `gti_lsp` is built whenever `GTI_BUILD_LSP` is enabled. It links `gti_project_services`
  for canonical read-only manifest discovery and selected configuration and
  `gti_macro_host` to run procedural macros, but does not construct compilation,
  backend, or native-process requests of its own. Its
  private JSON protocol machinery reuses the mandatory LLVM support dependency,
  so LSP availability no longer depends on discovering or bundling a separate
  json-c library.

The root `CMakeLists.txt` owns product targets, build options, the installed
target graph, and package/install rules. When `BUILD_TESTING` is enabled it
delegates once to `tests/CMakeLists.txt`; that file owns test executables,
corpus tools, and every CTest registration. Test executables retain their
project-build-root locations so repository scripts and structural evidence do
not acquire a path-dependent compatibility branch. A static CMake ownership
gate rejects test registrations or test-source paths returning to the root.

The installed `gti_compiler`, `gti_cpp_backend`, and `gti_llvm_backend`
archives form the public compiled backend boundary. One private
`gti_semantic_analysis` object target has
exactly one client: its objects enter `gti_compiler`, it exports no target, and
it cannot link back to the compiler archive it helps construct. This makes the
already-separated semantic implementation units one real build-DAG node. The
node precompiles only its private declaration/state contract; that optimization
was retained after measuring reduced aggregate semantic compile work, not as a
substitute for the source ownership split.

Other semantic, MIR, lowered-program, and C++ backend APIs enforce direction
through self-contained headers and repository boundary checks rather than
additional object targets without independent clients. Formatting-only C++
writers are additionally forbidden from including MIR or `LoweredProgram`
authority. The partitioned compiler tests similarly reuse one test-only
precompiled fixture after a measured reduction; the neutral emitter-fixture
trial is deliberately absent.

`gti_driver` exposes `compileWithBackend` as the generic whole-program backend
seam. The driver runs the same frontend and optimization gates, constructs and
verifies one `LoweredProgram`, and then invokes a caller-provided `Backend`
with only that value. `CompilationRequest::withBackend` and
`compileToSelectedBackend` add immutable built-in executable selection while
preserving `compileToCpp` for explicit library clients. If construction or
artifact generation fails, the driver
returns `CompilationStatus::BackendFailure` with a structured entry-anchored
diagnostic and the retained frontend source/diagnostic snapshot.
The CLI renders that diagnostic and returns its ordinary compilation-failure
status; it does not depend on an exception escaping to a CLI-only handler.

Definition closure is an explicit immutable `CompilationRequest` policy,
independent of requiring `main`. Both `compileToCpp` entry paths derive a
`withDefinitionClosure()` request before frontend analysis, so a selected
ordinary GTI call without a definition receives `GTI-S2106` rather than reaching
backend emission. C++ fragments still need no entry point. Compiler-library
clients may select this policy for checks or custom backends; open fragment
analysis and MIR-only inspection remain available. Native declarations,
intrinsics and runtime bindings retain their own implementation contracts.

`include/gti/target.h` owns the selected target vocabulary and the immutable
`TargetDataLayout` value carried through these layers. The public value contains
only GTI domains, byte sizes, ABI/preferred alignments, pointer width, and
endianness; no LLVM or native compiler type crosses the interface. Private
`src/compiler/target.cpp` code uses `llvm::Triple` only to normalize and
classify a spelling, then maps it into the GTI representation. The parser uses
the same `os`/`vendor`/`arch` property vocabulary rather than maintaining a
second spelling table.

`gti_driver` owns the immutable `AnalysisConfiguration` that combines one
selected target, execution profile, runtime profile, and normalized
configuration flags before source loading. A raw `TargetInfo` advertises no
runtime capabilities. `RuntimeProfile::Hosted` derives `threads` only for a
supported target; the safe `None` profile leaves it false. Direct/project CLI
adapters and the LSP select the hosted profile because they describe the
installed hosted toolchain. Frontend, HIR, MIR, optimizer, and backend phases
only consume the resulting `TargetInfo`; none infers support from the target
OS, execution profile, public library spelling, or native arguments.

The current supported set is arm64 or x86_64, little-endian, 64-bit, on macOS,
Linux, or Windows. `parseTargetTripleResult` distinguishes malformed triples
from unsupported architecture, endianness, and operating-system cases, while
the compatibility `parseTargetTriple` wrapper returns only an optional target.
`Frontend` rejects a selected target whose data-layout value is unsupported
with `GTI-S2062` after source loading and before parsing, semantic selection,
HIR, MIR, optimization, or backend invocation. A compiler-library caller that
assembles `TargetInfo` directly is checked against the same OS, vendor,
architecture, and layout vocabulary; assigning a canonical layout to an
unknown target name does not bypass the boundary.

Both executable backend libraries depend on `gti_compiler`, and `gti_driver`
depends privately on them for selected native paths; reverse dependencies are
forbidden. `gti_llvm_backend` privately links the exact LLVM
`Core`/`nativecodegen` closure while `gti_compiler` retains its support-only
surface. The configured component manifest and link-surface test prevent that
closure from leaking onto other targets.
All are installed static exact-version libraries without a stable cross-version
compiler ABI promise. Installed consumers use `find_package(GTI CONFIG)` and
the `GTI::compiler`, `GTI::cpp_backend`, `GTI::llvm_backend`, `GTI::driver`,
and `GTI::runtime` targets rather than linking archive paths by hand. Those
targets carry their required LLVM link dependencies. Self-contained release packages
include the pinned LLVM archives; a package produced against system LLVM
requires that exact LLVM CMake package on the consumer machine. A CMake project
consuming a system-LLVM GTI package must enable both C and C++ before
`find_package(GTI CONFIG)`, because some supported LLVM distributions run C
feature probes while loading their package configuration. The bundled release
package does not load a downstream LLVM package.

### One pinned LLVM

GTI uses one LLVM everywhere, so what developers build, CI tests and benchmarks
measure is what ships. `GTI_PINNED_LLVM_VERSION` in `CMakeLists.txt` (LLVM
23.1.4, with its source tarball's SHA-256) is the single source of truth:

- Release, nightly and beta packages bundle exactly that version
  (`-DGTI_BUNDLE_LLVM=ON`, forced by `GTI_RELEASE_BUILD`), built from the
  hash-verified tarball and cached by `llvm-prebuilt.yml`. CMake downloads the
  tarball itself, with up to six attempts and growing waits, because GitHub's
  release CDN returns transient 5xx responses. It verifies the pinned hash
  before FetchContent sees the file. Setting `GTI_LLVM_SOURCE_CACHE` to a
  directory keeps the verified archive across build trees.
- Every other build uses an installed LLVM of the same major. CMake refuses any
  other major at configure time, and without `LLVM_DIR` it looks first in
  Homebrew's `llvm@23` and Ubuntu's `/usr/lib/llvm-23`. Distribution packages
  follow the release branch's point releases, so only the major is enforced
  there.
- CI installs that major through `scripts/configure_ci_toolchain.sh`, which
  reads it from `CMakeLists.txt`. On macOS that's Homebrew `llvm@23`. Ubuntu
  does not package LLVM 23, so on Linux it comes from apt.llvm.org, whose
  signing key is trusted only with its pinned fingerprint. Ubuntu CI scopes APT
  to the runner's Ubuntu archive and security sources and the LLVM release lines
  required for the job, including the reviewed Clang line for coverage.
- Local tooling (`scripts/install_neovim_local.py`, `scripts/remote_runner.py`)
  discovers LLVM through `scripts/llvm_pin.py`, which reads the same pin.
  `python3 scripts/llvm_pin.py --cmake-dir` prints an installed match for
  `-DLLVM_DIR`.

`-DGTI_ALLOW_UNPINNED_LLVM=ON` accepts another major with a warning, for trying
a future LLVM before moving the pin. No workflow sets it, and results from such
a build, including benchmarks, do not describe shipped GTI. Moving the pin is
one edit to the version and hash in `CMakeLists.txt`. CI, local discovery and
the prebuilt LLVM cache key all follow it.

## Published Toolchain Channels

Source lives on GitHub (`lang-gti-official/gti`), and toolchain releases
publish to its GitHub Releases through `.github/workflows/nightly.yml`, described
under [GitHub nightly publication](#github-nightly-publication), and the
[release train](#github-release-train) (`train.yml`, `beta.yml`, `backport.yml`,
`rollback.yml`). The plugin downloads them from
`https://github.com/lang-gti-official/gti/releases/download/<tag>/<asset>`.
A Lazy checkout runs its own installer, so a Git tag cut before this switch
still downloads from the frozen self-hosted Gitea release (`gti-lang/gti`),
whose archives no longer advance.

The `nightly` channel reads the rolling `nightly` release. The default `stable`
channel downloads `v<VERSION>` for the checkout's `VERSION`, which the release
train publishes. A checkout whose `VERSION` has no stable release (main, or a
beta tag) fails with an error that names that tag and the nightly channel
(`vim.g.gti_channel = "nightly"` or `GTI_CHANNEL=nightly`). Before a stable
download, and before reusing an installed stable toolchain, the installer reads
the [release status](#release-status-and-rollback) and refuses a yanked version
with its reason and the newest stable version that is not yanked; an
unreadable status stops a new installation and keeps an installed one. A
locally built archive (`scripts/install_neovim_local.py`) is installed offline
without that check. The installer never falls back to Gitea, to another
version, or to a nightly build on its own, and has no beta channel: a beta's
archives are downloaded from its prerelease.
The plugin uses a full HTTPS Git URL, not owner/repository shorthand. Archive
shapes exist for Linux x64, Linux arm64, and macOS arm64, but an archive is
published only after native validation on its platform. Full integration produces the GitHub nightly
packages for `linux-x64` and `darwin-arm64`. `linux-arm64` is not packaged: the
runtime's raw atomic lanes (`runtime/src/atomic_lane.h`) have no reviewed
linux-aarch64 compiler profile, so no admitted compiler exists for it. TODO:
add the `ubuntu-24.04-arm` matrix entry once a runtime-safety review admits a
linux-aarch64 profile. Do not infer a platform's availability from a tag or
serve an older asset for a platform the current build did not produce.
Version `v0.299.0` is the final historical macOS x64 toolchain; source
compilation can still target or run on Intel macOS when its prerequisites are
supplied locally.

`scripts/install_neovim_local.py` is a macOS-only local installation workflow:
it builds with system LLVM, stages `gti_toolchain`, smoke-tests a checksummed
archive, and activates it through the existing Lua release installer without
network downloads. It writes a local-checkout Lazy spec with explicit tool
paths and downloads disabled, backing up an existing different spec only after
`--replace-config`. It also publishes `gti`/`gti_lsp` symlinks in `~/.local/bin`
(or `--bin-dir`) to the complete installed toolchain. Existing different
commands require `--replace-bin` and receive preserved backups; command-pair
publication rolls back on failure. `--no-terminal` retains editor-only setup.
Shell configuration is not modified; a PATH shadow is reported explicitly.
`--activate-only` validates the installed resources and both executable
versions against the installed VERSION, then activates commands/configuration
without consulting LLVM or rebuilding. It reports the installed version even
when the checkout is newer. This permits recovery after Homebrew removes build
prerequisites while the bundled runtime remains usable. It preserves a supplied
build directory's generator and
does not change source compilation, project manifests, LSP semantics, or release
publication authority. Discovery accepts only LLVM 23, GTI's pinned major
(`scripts/llvm_pin.py`), and considers
retained versions without assuming
an Intel or Apple Silicon installation prefix. Existing build generators are
preserved while configuration/install rules are refreshed.
`--gtiup [NAME]` replaces the archive, Lazy spec and terminal-command
activation with gtiup's linked toolchains (gtiup 0.5.0 or later, checked before
any work). It installs `gti_toolchain` into a staging directory beside a new
timestamped prefix under `~/.local/share/gti/linked/NAME`, renames it into place,
validates the installed resources and executable versions, then runs
`gtiup link NAME PREFIX` and, unless `--no-default`, `gtiup default NAME`. A new
prefix per build keeps running language servers on their own files while gtiup
switches in one state update. Only prefixes carrying the installer's
`.gti-local-link.json` marker are pruned, newest `--keep` retained, never the
linked one; a failed install or validation leaves no prefix behind.

The default (also explicitly `--nightly`) selects the canonical GitHub `nightly`
tag directly: the commit the published nightly toolchain was built from, the
newest commit that passed full validation. It builds CLI, LSP and parser
together in a persistent detached worktree under the primary checkout's
sibling `gti-nightly-installs/<full-commit>`. It never switches or resets the
calling checkout or incorporates its uncommitted work. An existing source
worktree must remain clean, detached and at that exact commit; modifications or
new commits cause refusal. The complete installation and Lazy config point at
that selected source. The staged archive includes `share/gti/BUILD_ID` (the
same identity stamp as the published nightly archive), and output reports
commit and version. This selects the user's active ordinary tool commands using
the existing backup/activation rules; it does not create a second set of
executable names.

`--local` builds this checkout instead. Nightly with `--activate-only` is
rejected because source selection requires a new build; use
`--local --activate-only` to activate this checkout. The default dry run only
resolves and reports the remote source (no fetch or local writes); unlike
`--local --dry-run`, it cannot inspect the selected checkout's
build/prerequisites until that checkout exists. A missing nightly tag fails
without installing anything. The preview channel is retired: `--preview` fails
with that explanation rather than silently building another source, and local
installs made before the retirement keep reporting their `PREVIEW_SOURCE`
until replaced. Installation is opt-in.

There is no maximum-major admission check: system packages must provide the
required APIs, RTTI, approved support targets, and an exactly matching Clang
package. LLVM 23.1.2 has been built and tested; admission of a later release is
not a substitute for compatibility validation. The bundled release pin is
unchanged. The local installer resolves cached Homebrew aliases on every run
and supplies the matching concrete LLVM/Clang CMake paths. It permits an
explicit dependency change in the same build directory while retaining the
source-checkout and optimized-build checks. A raw developer executable can
stop loading after Homebrew replaces a dylib ABI; reconfigure and rebuild it,
rather than substituting a differently versioned dylib. Installed toolchains
remain insulated from that upgrade by the runtime bundle described below.

On macOS, the `gti_toolchain` CMake install step runs
`scripts/bundle_macos_runtime.py` for both system and bundled LLVM builds. It
resolves the non-Apple runtime dependency closure before modifying staged
copies, gives the configured libclang identity precedence over volatile
Homebrew `opt` aliases, includes dependency licenses, rewrites references
relative to each loader, and ad-hoc signs and verifies the resulting tools and
dylibs. An unresolved/ambiguous dependency or missing license fails installation
before activation; a different dylib ABI is never substituted for a missing
one. `share/gti/host-runtime.json` records the copied runtime paths. The installed
CLI/LSP no longer depend on Homebrew directories. This runtime portability does
not change the binary's architecture or minimum macOS version, bundle build
prerequisites, or make a system-LLVM CMake developer SDK self-contained.
Builds default to all detected logical CPUs (one if detection is unavailable),
at normal process priority. `--jobs N` overrides the job count; the dry-run and
normal output both report the selected parallelism.

### Managed toolchains

[`gtiup`](https://github.com/lang-gti-official/gtiup) is a standalone C++
toolchain manager maintained, tested and released in its own repository. Its
manager binaries and installer need neither Python nor a compiler. Its CI never
builds GTI or LLVM; compiler archive publication stays in this repository. The bootstrap
places `gtiup`, `gti` and `gti_lsp` proxies in `$GTIUP_HOME/bin` (default
`~/.gtiup/bin`). Installation is explicit; neither compiler invocation nor
Neovim downloads a missing selection. The manager resolves command overrides,
`GTIUP_TOOLCHAIN`, the nearest ancestor `gti-toolchain` file, then the persisted
user default. Explicit version tags remain separate from moving channel
selections. The selected compiler and language server resolve to real paths in
one immutable, checksum-named directory with their matching packaged resources.

Downloads use fixed canonical GitHub release URLs. The manager checks archive
checksums, source identity (`BUILD_ID` for rolling channels) and packaged
VERSION before atomically updating settings under a
process lock. Extraction rejects path traversal, special files, hard links,
symlink-parent writes and symlink targets containing parent traversal. Install
and update fail closed on absent or revoked releases; they never substitute an
older or different channel. Existing installations stay usable offline; release
revocations are checked during download, not every compiler invocation.
GitHub publication attestations are available separately; the manager's trust
boundary is HTTPS downloads plus published checksums and embedded identity.
Updates retain old immutable directories; explicit `gc` removes unreferenced
managed directories after the user has stopped processes using them.

`gtiup link NAME PREFIX` registers an existing install prefix, such as one
produced by `cmake --install build --prefix <dir>`, as a named toolchain that
every selection mechanism accepts. The prefix is used in place; gtiup validates
that `bin/gti` (and `bin/gti_lsp` when present) are executables inside it, and
never downloads, updates, garbage-collects or deletes a linked toolchain.

The former preview channel is retired. Its `preview.yml` publisher, combined
admission (`preview_admission`), submission queue and remote packaging scripts
were removed; the frozen `preview` branch and GitHub release are left for the
owner to delete. gtiup refuses to install or update preview and suggests
nightly, while an already installed preview keeps working until uninstalled.
Neovim managed mode delegates compiler/LSP/parser selection to gtiup.
The `gti_toolchain` install component includes the parser's GTI and markup
query files under `share/gti/parser/queries/`. The release archive requires
both sets. They participate in the shared compiler input identity, including
for LSP-only and source-library reuse. See [query selection](lsp.md#toolchain-selection-in-neovim)
for editor behavior and compatibility with earlier installations.

### Independent compatible LSP updates

The source remains in this repository. `gti_lsp` and its snapshot-state library
can be rebuilt against an installed, full-CI-validated SDK using
`GTI_REUSE_TOOLCHAIN=<prefix>` and `GTI_REBUILD_LSP=ON`. The SDK exports
`GTI::project_services`, `GTI::macro_host`, the compiler libraries and pinned LLVM support headers;
this build does not compile the compiler, native runtime, bindgen or backends.

Every new toolchain contains `share/gti/LSP_COMPATIBILITY.json`. Its identity
hashes Git tree records for shared inputs including the compiler, standard
library, runtime, parser, version, build configuration and orchestration.
Protocol adapters, editor integration, tests and documentation do not affect it.
This conservative source identity is a compatibility requirement, not an ABI
promise across differing compiler versions. Source-only library CI refreshes
it when replacing the library. Older packages without this metadata must first
receive a complete toolchain update.

The focused LSP CI lane admits only allowlisted protocol/editor changes and
their test/documentation companions. It requires an ancestor full-CI SDK with
identical shared inputs; otherwise it falls back to full integration. Shared
frontend, semantic-query, cache, runtime, parser or build changes still require
full CI. The lane runs registered LSP consumers, frontend/project checks,
compiler pipeline, Neovim integration, installed checks and native smoke on
both supported platforms. It seals the reused compiler and resource bytes and
retains complete toolchain packages with exact compiler-origin provenance.

`lsp.yml` publishes immutable, non-latest prereleases from successful integration
packages whose source reached main. It verifies both platform archives and their
exact source/run/attempt, extracts the already-tested LSP, embeds component
identity, checksums and attests the archives. No rebuild occurs in publication.
Its plan, downloaded packages and component output live in runner temporary
storage, separate from the checkout's `packages/` source tree. The downloaded
directory must contain only the exact admitted archive, checksum and provenance
files; unrelated files still fail artifact validation.
Tags are `lsp-<compatibility>-<run-id>`; serialized publication rejects divergent
or older compatible sources. Uploads remain hidden in a draft until every
asset is present with the expected digest; retries resume matching assets
without overwriting them. Compiler channel tags remain independent.

With a compatible version of gtiup, `gtiup update lsp [channel]` explicitly
updates only the selected toolchain's LSP. Omitted channel uses the same project,
environment and default selection as `gti`. The manager checks the compatibility
manifest, exact platform/source/run identity, archive checksum and embedded
metadata before activation. It creates a new immutable prefix using hard links
for the unchanged compiler/resources and replaces only the LSP. Failure leaves
the active selection unchanged; proxies work offline. A complete channel update
resets the component override to that bundle's LSP. `gtiup show` identifies the
component; `gc` removes old unreferenced prefixes only on explicit request.
No installation or download occurs on compiler or editor startup.

### GitHub tip publication

The rolling `tip` prerelease is the fastest channel: the newest main commit
whose production archives built and passed the installed-toolchain checks. The
`tip` job of `full-validation.yml` publishes it as soon as both `package` jobs
of a push run succeed, without waiting for the integration shards, so it
normally trails a merge by one package build. It makes no claim about the
complete suite. A commit that later fails full validation stays published as
tip until a newer commit replaces it; nightly never selects it.

The job builds and tests nothing. `release_artifacts.py tip` verifies the run's
package provenance and each archive's embedded `BUILD_ID`, then copies the
archive bytes unchanged to `gti-tip-<platform>.tar.gz` with a matching
`.sha256` line and a `BUILD_ID` asset: the shape a rolling-channel installer
expects, and the same bytes nightly serves if it later selects that commit.
Full validation runs every main push at once, in its own per-commit
concurrency group, so tip jobs of several commits overlap and finish in any
order. `resolve_release_source.py claim-tip` applies nightly's newer-wins rule
against `refs/tags/tip`: a commit the published tip already descends from is
skipped, and the tag moves only through a lease on the value admission read; a
lease lost to a concurrent claim is decided again rather than forced. A claimed
publication then waits (`await-tip`) until no older commit's tip job is in
progress, and stops before each upload once a newer claim names the tag, so
the newest claim uploads last and the release's archives and `BUILD_ID` belong
to it. The job has no concurrency group: a job-level group cancels its pending
job, which would cancel that whole run. Archives upload before `BUILD_ID`. The
job is `continue-on-error`: a failed tip publication never changes the run
conclusion that nightly selection reads. Tip advances once per merge whose
packages pass.

The `tip` release must exist before release immutability is enabled, for the
same reason as `nightly`: a release published afterwards cannot replace its
assets or move its tag.

### GitHub nightly publication

`.github/workflows/nightly.yml` runs daily at 02:00 UTC and on manual dispatch.
It publishes only the rolling `nightly` channel. Stable `v<VERSION>` releases
come from the [release train](#github-release-train), which cuts the commit
this workflow published.

Source-only standard-library merge groups may instead reuse an ancestor's
validated production compiler when all native inputs match exactly. They run
the affected library owners/consumers and installed checks on both platforms,
then package the candidate's new stdlib with unchanged compiler/runtime binaries.
`BUILD_ID` identifies the assembled source revision; `COMPILER_ORIGIN.json` and
artifact provenance retain the compiler's original revision, full CI run/attempt
and native-input digest. Missing compatible evidence selects full CI. See the
[source-only CI contract](agent-workflow.md#required-ci-and-the-merge-queue).
This successful integration also qualifies for nightly publication; an
arbitrary PR pass or merge exception still does not.

1. **Build and validate after integration.** `full-validation.yml`, on every
   main head, builds production archives on `ubuntu-24.04` (`linux-x64`) and `macos-26`
   (`darwin-arm64`). Each uses the reviewed compiler from
   `scripts/configure_ci_toolchain.sh`, configures
   `-DCMAKE_BUILD_TYPE=Release -DGTI_RELEASE_BUILD=ON` with pinned bundled
   LLVM/Clang, builds, stages `gti_toolchain` into a fresh directory, and runs
   the installed CLI/LSP/project, process-resource, managed-thread,
   atomic-runtime and installed-library consumer checks against that stage.
   The bundled LLVM/Clang objects come from the content-keyed release cache
   that `llvm-prebuilt.yml` maintains (see the agent-workflow document), so
   packaging restores rather than rebuilds LLVM.
   macOS installation generates and verifies `share/gti/host-runtime.json`;
   `cmake/PackageRelease.cmake` refuses a macOS stage without it. The stage
   becomes `gti-nightly-<platform>.tar.gz` with a `.sha256` sidecar and
   `share/gti/BUILD_ID` naming the exact source commit. Full integration also
   runs the per-commit suite (runtime harnesses at `-O0`, tests labelled
   `slow` excluded) in cost-balanced shards on the same bundled-release
   configuration, reusing the packaging job's object cache, and retains the
   system-LLVM fast checks, including the Linux system-LLVM installed
   consumers. The sanitizer gates (`sanitizers.yml`) and the slow tier
   (`slow.yml`) run daily on the published nightly commit instead; the
   release train requires both, nightly does not. If GitHub cannot supply
   earlier tier evidence during scheduled selection, the workflow tests the
   selected commit. Promotion still requires verified verdicts. The coverage
   gate proves each platform's inventory ran exactly once. Packaging is a
   required part of the `Full validation
   verdict`; the merge gate (`CI gate`) proves only build and fast checks.
2. **Select validated artifacts.** Nightly runs only from main's own definition
   in `lang-gti-official/gti`. It takes the newest commit on main's
   first-parent history, searching back from main head as far as the published
   nightly, whose full validation passed, or a dispatched exact 40-hex commit
   on main. Every main push gets its own full validation, started at once, so
   this commit normally trails main by at most one validation cycle and
   nightly never waits for main to stop moving. The choice follows main's
   ancestry, never which run finished last.
   `scripts/resolve_release_source.py select-nightly` requires successful full
   validation for the selected commit and its retained production artifacts: the `push` run of `.github/workflows/full-validation.yml` on
   `main`, or a dispatch of it for commissioning or artifact recovery. PR runs,
   automation-only passes and merge exceptions alone are not release evidence.
   Scheduled selection skips when nothing newer than the published nightly is
   validated. There is no fallback that stamps
   an older compiler with a new commit when the selected source has no artifacts.
3. **Download and verify.** Nightly downloads the artifacts from the selected
   successful CI run and attempt. Their manifest binds source commit, platform,
   bundled-release configuration, run/attempt and archive checksums. The run's
   latest attempt must show every required job green; the attempt nightly
   downloads from is the one that built both packages, which is older than the
   latest when only failed jobs were re-run (`validation-retry.yml` re-runs
   jobs that never got a runner), and then the latest attempt must list those
   same package executions (`release_artifacts.py package_attempt`). Missing,
   expired, mixed or mismatched artifacts stop publication. Nightly neither
   rebuilds the compiler nor reruns the full suite. A new full CI dispatch on
   main can recover unavailable artifacts while preserving the same validation
   obligations; a fixture-only rehearsal cannot produce publishable evidence.
4. **Publish.** One serialized job (`gti-nightly-publication`, never
   cancelled in progress) holds the workflow's only write token. It verifies
   every archive's checksum and stamped `BUILD_ID`, writes the `BUILD_ID`
   asset, and admits the build (`resolve_release_source.py admit-nightly`) only
   if the commit is on main and is newer than or equal to the commit the
   `nightly` tag names, so a slower publication never moves the tag backwards. Equality permits a failed publish job or an explicit
   dispatch to finish interrupted uploads after the tag moved; scheduled
   selection still skips unchanged main. An older commit is skipped, and a
   nightly tag outside main's history is an error. It then attests build provenance, moves
   the `nightly` tag with `git push --force-with-lease=refs/tags/nightly:<value
   admission read>` (an empty lease requires the tag not to exist), creates or
   edits the `nightly` prerelease, uploads archives and checksums before
   `BUILD_ID`, and only after every current asset is present removes any asset
   this build did not produce.

The installer contract is unchanged: it reads the `nightly` release's
`BUILD_ID` asset, downloads `gti-nightly-<platform>.tar.gz` and its `.sha256`,
and requires the extracted `share/gti/BUILD_ID` to match. A download that races
publication fails that identity or checksum check and installs nothing. Only
the moving `nightly` tag exists; dated per-build tags are not created, because
no client reads them and each would retain full archives.

`.gitea/workflows/release.yml` is the frozen predecessor. It built Linux x64
on each Gitea `main` push, archived stable before the nightly `BUILD_ID` stamp
when `VERSION` changed, and pruned nightly assets through
`scripts/sync_release_assets.py`. Gitea `main` no longer advances, so it does
not run; it stays only as the record of that contract. Manual macOS uploads to
Gitea releases are retired: GitHub-hosted `macos-26` runners package Apple
Silicon automatically.

Release archives explicitly use GNU tar format so macOS extended attributes do
not become AppleDouble companion files after extraction. This preserves the
installed runtime-header tree's content identity for relocated native cache
entries; the cache still hashes every real file in that tree.

### GitHub release train

`scripts/release_train.py` holds every train decision (unit tests:
`tests/release_train_test.py`; workflow shapes: `tests/ci_release_test.py`).
The workflows only pass validated values between those checks and `git push`
or `gh`. Every train ref is created by a plain push that fails rather than
overwrites; no tag or branch is ever forced, moved or deleted.

1. **Cut** (`train.yml`, job `cut`). The schedule fires daily at 09:00 UTC,
   after nightly and that day's sanitizer run on the nightly commit. A
   scheduled cut happens once per ISO week: it is due from Monday 00:00 UTC
   until one lands, so a day whose nightly has no sanitizer verdict yet retries
   the next day rather than losing the week. Only a release cut changes
   `VERSION`, so main's `VERSION` at the start of the week differing from its
   head means this week's cut has landed. A dispatch always runs and may cut
   again. Promotion is checked every day. The source is the commit
   the `nightly` tag names. It must be on main, carry the same successful full CI
   evidence nightly selection requires (`release_artifacts.py
   release_evidence`), have the complete uploaded nightly asset set with GitHub's
   digest of the final `BUILD_ID` matching that commit. There is no nightly
   age requirement: like Rust's beta branch or Firefox's merge day, the cut
   takes the current validated nightly and the 48-hour beta soak is the
   safety margin. It must also
   have a passing `Sanitizer verdict (<commit>)` from a scheduled or
   main-dispatched `sanitizers.yml` run and a passing
   `Slow tier verdict (<commit>)` from `slow.yml`; until both daily tiers pass
   on that nightly the train skips with a notice. A dispatch's optional
   `min_age_hours` can require a minimum age (measured from the commit's
   committer time, which the queue sets when it lands); nothing lowers the
   full CI evidence requirement. The train skips with a notice when a cut already landed
   after that nightly, when no fragment is pending, or when only fixes are:
   a train cut opens the next minor line, and patch releases come only from
   backports. It runs `cut_release.py` on a worktree of the nightly commit,
   commits the result with its `Release-Cut:` trailer, pushes
   `release-cut/<version>` and opens the pull request with the gti-rollup App
   token (a `GITHUB_TOKEN` PR would get no PR checks). It labels the PR
   `rollup=never` and `release-cut`, then waits up to 150 minutes for its
   `CI gate` holding only the read-only `GITHUB_TOKEN`. An App installation
   token lives one hour and cannot be extended, and the cut PR's checks take
   about that long, so a second App token is minted after the gate passes and
   queues the exact head with `enqueuePullRequest`. An open cut PR is resumed
   the same way instead of cutting again; one the queue rejected stops the train
   until it is closed (delete its branch with it). The PR body declares
   `release_version_policy` and `cut_release_policy` as its `Validation:` T1.
   The App has no Workflows permission and the cut touches only `VERSION`,
   `CHANGELOG.md` and `changes/`.
2. **Beta** (`beta.yml`). It runs on `push` to `main` and `beta/**`. A merge
   queue merge into main is a push made by GitHub, not with `GITHUB_TOKEN`, so
   it triggers workflows, as does merging a backport PR; only the train's own
   `GITHUB_TOKEN` tag and branch pushes trigger nothing. A daily 05:30 UTC
   schedule and dispatch are fallbacks, and selection is idempotent. On main,
   selection takes the newest first-parent commit whose `VERSION` differs from
   its first parent's and requires exactly one `Release-Cut: <that version>`
   commit among the commits it delivered. A `VERSION` change without one, such
   as imported history, is not a train cut. The beta is built from that cut
   commit, not from the queue's merge onto a newer main: the cut changes only
   release metadata on top of its full-CI-verified parent, the soaked nightly,
   so the beta is exactly the code nightly users ran. The cut's parent needs
   full CI artifact evidence (queue or main recovery dispatch); the landing
   merge separately needs ordinary merge-queue evidence. Retained source
   artifacts are required for this admission too; expiry stops the train.
   `beta/<major>.<minor>` must not
   already hold another commit. On a `beta/X.Y` push, selection verifies the
   backports since the line's newest beta, refuses pending user-visible
   fragments, publishes nothing when `VERSION` is already stable, and numbers
   the next beta. Beta retains its own bundled production build and
   installed-toolchain checks on the beta commit, restoring the release object
   cache `llvm-prebuilt.yml` warms; it re-runs no release suite, because a
   main cut changes only release metadata on top of its full-CI-verified
   parent and a line commit was proven by its backport pull request's own
   release-suite shards and merge-shards gate (`backport.yml`). The nightly
   artifact-reuse path does not relabel a nightly package as a versioned
   beta: the release cut changes the embedded version and archive identity.
   The
   serialized publish job (the only one that writes) re-verifies the asset set,
   admits the beta (the tag is absent or already at that commit, and a newer
   push did not supersede it), attests build provenance, pushes
   `v<VERSION>-beta.<K>`, replaces any leftover draft, creates a draft
   prerelease that is never latest, uploads, publishes it, and only then
   creates `beta/<major>.<minor>`, so a refused branch push cannot block the
   published beta.
3. **Backport** (`backport.yml`). A pull request into `beta/*` labelled
   `backport` runs `Backport provenance` with main's own copy of the checker,
   so the PR cannot weaken it. Every commit must be a `git cherry-pick -x` of a
   commit already on main, with the same `git patch-id`, or a
   `Backport-Adjusted: <reason>` trailer explaining a resolved conflict. Merges
   and `VERSION` changes are refused, except one final release cut that
   advances only the patch version and changes only release metadata.
   Pending user-visible fragments require that cut, so a beta's `VERSION` and
   CHANGELOG always describe its content: a user-visible backport becomes
   `vX.Y.(Z+1)-beta.1`, an internal one `vX.Y.Z-beta.(K+1)`, or nothing once
   `X.Y.Z` is stable. The complete suite then runs on the release configuration
   in cost-balanced shards, and `Backport gate` requires both. The main
   ruleset and merge queue do not cover `beta/*`; the proposed `beta` ruleset
   requires a PR merged by rebase (picks keep their `-x` lines), an up-to-date
   branch, `CI gate` and `Backport gate`. It does not require linear history:
   a line starts at a release cut on main's merge-queue history, which that
   rule rejects when the branch is created, and rebase-only merges already
   keep the line free of new merge commits.
4. **Promotion** (`train.yml`, job `promote`). Candidates are versions with a
   beta newer than every stable tag; a version a higher patch beta on its line
   supersedes is skipped. From the highest down, the version's newest beta
   must be a published, not withdrawn prerelease that has soaked 48 hours
   since publication, and no open issue labelled `release-blocker` may name
   the version in its title or body (`0.494.0`, `v0.494.0` or any
   `0.494.0-beta.K`; `10.494.0` or `0.494.0.1` do not count). The beta's code
   must have passing sanitizer and slow-tier verdicts: a release cut that
   changes only release metadata is covered by its nightly parent's verdicts,
   and any other beta commit (a backported line) needs its own, from
   `sanitizers.yml` and `slow.yml` dispatches naming that commit. A dispatch's
   `soak_hours` may lower the soak; the stable notes record it. The job waits
   for the protected `stable` environment's approval and then re-admits the
   beta. That recheck rejects the selected beta if a newer stable release or
   a newer patch beta on the same line arrived while approval was pending.
   It downloads the beta's assets, verifies their checksums, channel
   neutrality and the beta workflow's provenance attestation, pushes
   `v<VERSION>` at the beta's commit, uploads the same files to a draft,
   reads the draft's assets back through the API and compares every archive
   byte and member before publishing the release as latest, and records the
   version in the release status. Promotion never rebuilds or repackages.

**Same bytes.** A stable-channel archive from `cmake/PackageRelease.cmake` is
named `gti-v<VERSION>-<platform>.tar.gz`, identifies itself only by
`share/gti/VERSION`, and carries no `BUILD_ID`; the binaries embed only the
CMake project `VERSION` (`GTI_VERSION`). Nothing in it names a channel, and a
beta is built from the release cut whose `VERSION` is the stable version, so
the beta publishes the stable archive itself and promotion republishes the
same files: nothing is re-stamped. `release_train.py same-bytes` proves it per
file, and packaging refuses a stage that nightly archive production already stamped
with `BUILD_ID`. Only the release around the files differs: tag, title, notes
and prerelease flag.

#### Release status and rollback

The `release-status` branch holds one document, `release-status.json`
(schema 1): `stable`, the published stable versions in ascending order;
`yanked`, entries of `version`, `reason` and `at`; and `withdrawn`, beta tags
with a reason and time. Promotion and `rollback.yml` append to it with
fast-forward commits, never forced, so its history is the audit log. It is a
branch, not a release asset, because GitHub release immutability locks a
published release's assets. The installer reads it from
`https://raw.githubusercontent.com/lang-gti-official/gti/release-status/release-status.json`.

Beta publication first initializes this document with empty lists when the
branch does not yet exist, so the first beta is installable before any stable
promotion or rollback. The dedicated `beta.yml` status job runs current `main`
orchestration after successful selection, including a no-build selection, and
must succeed before packaging or publication. Initialization validates and
preserves existing records; a concurrent writer is retried without force or
history replacement. A malformed existing document fails rather than being
reset. To recover a missing registry for an already published beta, dispatch
`beta.yml` from `main`; no release or archive needs to be changed.

`rollback.yml` is dispatch-only and runs behind the `stable` environment.
`withdraw-beta` records the beta as withdrawn, so promotion never selects it,
and edits its prerelease's title and notes. The prerelease stays as evidence:
deleting an immutable release would also retire its tag name for good.
`yank-stable` records the yank, banners the release notes and marks the
newest non-yanked stable release latest. The yanked tag stays, so Lazy's
`version = "*"` can still resolve it until a newer stable exists; the
installer then refuses it, names the newest non-yanked stable version, and
never installs that one instead on its own.

Lazy's `version = "*"` resolves the highest plain `vX.Y.Z` tag. Its semver
range requires a candidate's prerelease to equal the range's own, which `*`
has none of, so `v0.494.0-beta.1` is never selected and `nightly` does not
parse as a version (lazy.nvim `lua/lazy/manage/semver.lua`, `Range:matches`).
Stable tags therefore stay plain `v0.N.x`, above the imported `v0.332.0`.
Pinning `version = "0.494.0-beta.1"` selects that beta's commit, whose stable
channel looks for the not yet published `v0.494.0`.

Stable versions describe user-visible toolchain behavior. Pull requests never
edit `VERSION` or `CHANGELOG.md`; a shipped change adds a
[changelog fragment](../../changes/README.md) `changes/<name>.<kind>.md`
(`breaking`, `feature`, `fix` or `internal`), and a release cut
(`scripts/cut_release.py`) assembles the pending fragments into one CHANGELOG
section and the next version. Only a commit carrying `Release-Cut: <version>`,
matching the `VERSION` it writes, may change `VERSION`; concurrent pull requests
therefore never contend for a version number. Internal compiler or runtime
work, tests, and documentation alone retain `VERSION` and reach users through
nightly. `scripts/check_release_version.py` conservatively identifies
potentially shipped files, including deletions and moves. A range with shipped
changes passes when it adds a valid fragment or a release cut; otherwise each
affected commit delivered by the checked range must carry these Git trailers. A merge commit is judged only by what differs from the
automatic merge of its parents (`git merge-tree`), which is its conflict
resolution: a hosted pull-request merge or an upstream reconciliation merge
introduces nothing, even when both sides touched the same files, carries no
trailers, and relies on the branch commits it delivers, each judged on its
own. CI judges a pull request from its merge base with `main`, not from the
tip of `main`.

```text
Release-Impact: internal
Release-Reason: Explain why no user-visible behavior or public API changes.
```

This is an explicit author/reviewer impact assertion, not automated proof that
a change is invisible. User-visible fixes still need a `fix` fragment and new
or changed surface a `feature` or `breaking` one; the cut turns them into a
patch or minor increment. Missing, duplicate,
malformed, or reason-free declarations fail the check, and a later internal
commit cannot excuse earlier unclassified changes. Versions may not decrease;
an internal declaration cannot authorize version churn. Documentation-only
changes need no trailer. A `VERSION` advance on main publishes a beta through
the release train, and stable follows only by promotion; never push a `v*` tag
by hand.

## Live Build Progress

Executable direct compilation and project `build`, `run`, `test`, and `check`
report live, Cargo-style aligned phase verbs on stderr. A successful build can
look like this (counts and timings are illustrative):

```text
  Building  tea (dev, arm64-apple-macos)
   Loading  source graph
   Loading  24 source units
     Cache  checking build cache
   Parsing  24 source units
  Checking  tea
Optimizing  program (-O2)
Publishing  executable and build cache
  Finished  tea (2.81s)
```

A package's `Building` row appears with its first work. A compiled package whose
inputs all match its last build has none, so it gets one `Fresh  <name>` row
with the time of that comparison instead. A live terminal shows `Building` for
it only while the comparison runs.

HIR/MIR lowering, backend emission, native compilation and linking, and native
dependency preparation are backend detail. They are still observed, but they
get rows only under `--verbose`, which restores `Lowering`, `Emitting` and
`Native` between `Checking` and `Publishing`. While one of these hidden stages
runs, the live display shows `Building  <name>` with the build's total elapsed
time instead, so a long native link does not look like a hang. Project `check`
uses `Checking` for its initial banner and overall elapsed-time rows instead.
It still reports `Lowering` under `--verbose`; checking does not generate or
link an executable, and progress labels do not alter analysis or caching.

`--progress=auto` is the default: a capable stderr terminal updates one active
row in place, refreshing elapsed time every 200 ms. Redirected streams and
`TERM=dumb` retain durable stage transitions without cursor controls. A silent
stage emits an elapsed-time heartbeat every ten seconds in that log mode.
`--progress=plain` forces durable output even on a terminal;
`--progress=never` disables this telemetry without suppressing diagnostics or
the existing artifact/test summaries. `--color` and `NO_COLOR` govern colours
independently; forcing colour on a redirected stream never enables cursor
rewriting. Live rows are bounded to the terminal width and source/path control
bytes are escaped.

Native dependency `Built`/`Reused` summaries are durable messages, including
under `--progress=never`. They and captured verbose build-script output go
through the renderer's synchronized message writer: it clears any unfinished
live row, writes complete lines, and leaves subsequent telemetry enabled.
Captured output missing its final newline receives one before the next summary.
This coordination does not add terminal controls to redirected or plain output.

Timings use a monotonic clock. Completed phase rows show a duration for slower
work (at least 100 ms in terminals, one second in logs); `Finished`/`Failed`
always includes total elapsed time. A heartbeat means the operation remains
pending, not that the compiler or native subprocess is proven to be advancing.
There are no estimated overall percentages or completion times.

Speculative module probes and proposed import-fix checks do not inherit the
user compilation's progress observer. Import suggestions and their validated
diagnostic fixes remain available, but internal recovery analyses do not emit
additional top-level `Loading`, `Parsing` or `Checking` sequences, including
under `--verbose`.

Source-unit totals come from the canonical loaded graph, including the prelude
and dependencies. Parsing publishes actual per-unit events; `--verbose` exposes
those paths and a slow interactive parse shows the current path. Semantic
analysis, HIR/MIR lowering, optimization, and backend emission remain
whole-program stages: the CLI does not invent a per-file semantic or object
compilation counter. Under `--verbose`, declared native sources report their
exact source paths; the final representation compilation and link are honestly
one `Native` stage, and native dependency build scripts have a separate row.
Darwin symbol collection always has its own row. Neither the emission row nor
the native row names the selected backend or its compiler executable. Exact
commands remain available under `--verbose`.

Human-readable build output describes GTI work rather than exposing the current
representation language. Retention summaries say `Kept backend representation`.
The legacy `--emit-cpp`, `--keep-cpp`, `--cxx`, standard-selection flags, manifest
keys, artifact extensions and machine-readable metadata/provenance fields stay
unchanged for compatibility; this presentation policy does not promise a new
backend or change the representation itself.

Backend generation exceptions produce an entry-anchored `GTI-B0001` diagnostic
without the backend name or implementation exception text. `CompilationResult`
retains the complete developer details separately. Executable builds preserve
those details, or a failed native invocation's exact command, exit status,
driver diagnostic and captured tool output, in a fresh private temporary
`backend.log`. Direct emit-only CLI failures use the same log writer. The CLI
reports the saved log path; `--verbose` additionally exposes the raw evidence.
Logs are retained outside outputs/caches and POSIX directories/files are
owner-only. If saving fails, the original evidence is displayed instead of
being silently lost or claiming a saved file. They may contain sensitive native
arguments, so review them before including them in a bug report.

A retained artifact is identified explicitly as `backend 'c++' representation
saved at <path>`, or `backend 'llvm' representation` for a native object: its
format is relevant when inspecting evidence, not as the language's public
compilation model. That line is emitted only when retention
actually occurred. An emitter failure before artifact construction reports a
log, not a nonexistent representation. A native compilation/link failure is
reported as a backend build failure, not automatically an internal compiler
bug: missing tools, native libraries and link inputs can also cause that stage
to fail. Handwritten native source failures keep actionable tool diagnostics
under language-neutral `native source` headings. GTI build-script compilation
uses the same preservation/reporting contract. Failure exit codes, previous
artifact preservation and successful output bytes remain unchanged.

An optional caller-owned `ProgressObserver` observes synchronous begin/update/end
events through the compiler frontend and reusable driver entry points.
`ProgressScope` times only observed work; ending a phase does not assert success.
Events borrow detail strings only during their callback, and neither caches,
results, artifacts, nor compiler workers retain an observer. The compiler
reports its own work; the driver reports cache/native/publication work; only
the CLI owns colours, terminal state, output, and the heartbeat thread. A null
observer leaves library and LSP clients silent. Progress policy never enters an
immutable semantic/build request, provenance sidecar, or cache key.

A cache hit reports `hit; restoring executable` and skips parsing, semantics,
lowering, emission and native compilation. `run --no-build` does not create a
build display. Direct emit-only modes remain silent by default for tooling;
explicit `--progress` enables observation for them. Project emit-MIR supports
the same display. stdout—including generated/metadata data and executed
program output—is unchanged. The heartbeat is joined and transient rows are
cleared before diagnostics or program execution.

Parallel `build --all` disables child progress so captured diagnostics and
artifact summaries still replay in deterministic target-name order. The parent
reports its actual target waits, with target ordinal/count, while other children
may also be running. `--progress=never` preserves byte-identical serial/parallel
presentation; elapsed progress is intentionally not byte-stable. The display
does not imply that waiting for one target means the other targets are idle.

### Compile-time telemetry

`gti build --time-trace <new.json>` profiles one project target, including
project resolution, source preparation, build-cache validation, frontend and
backend compilation, native source waits, and the final native link. The trace
uses the existing Chrome Trace `traceEvents` format (`dur` is in microseconds).
`gti-build-*` spans contain the existing `gti-*` frontend and `llvm-*` spans;
`mir-borrow-contracts` marks production MIR borrow-contract verification. The
new opt-in checker still prints its own `region-check summary ... time-us=...`
when `GTI_REGION_CHECK=1`; its `region-check` trace span may overlap the MIR
span. Parallel native identity and source work may also overlap, so phase
durations must not be added to obtain elapsed time. `build --all` uses child
processes and does not accept a single-process time trace.

The project command also writes `gti: build timing startup_us=... build_us=...
peak_rss_bytes=...` to stderr. Startup covers CLI setup before tracing begins;
build time excludes trace serialization. Peak RSS is the driver's process
high-water mark, including profiler memory, and excludes native compiler and
linker child processes. An existing trace destination is refused, and a failed
trace write never replaces it. Timing collection is off by default.

`gti --time-trace <path>` writes a Chrome Trace Format profile of one
compilation through LLVM's time profiler. Every `PhaseTimeScope` in the
compiler contributes a nested, named region; tracing costs nothing when it is
off. The regions are the driver phases (`gti-source-load`, `gti-parse`,
`gti-semantics`, `gti-hir-lowering`, `gti-failure-metadata`,
`gti-mir-lowering`, `gti-optimize`, `gti-lowered-program`, `gti-backend`),
each optimizer pass (`mir-pass` with the pass name as detail, plus
`hir-compatibility-folding`, `mir-verify-input` and
`mir-verify-output-coherence`), the lowered-program builder's verification
and collection steps (`lowered-verify-*`, `lowered-collect`), the LLVM backend
(`llvm-admission`, `llvm-admission-inventory`, `llvm-lower`,
`llvm-module-transforms`, `llvm-optimize`, `llvm-codegen`,
`llvm-partition`, `llvm-unit-load` and `llvm-codegen-unit`, with LLVM pass
events inside optimization), HIR's concrete instance analyses
(`hir-instance-analysis` with the declaration as detail, `hir-verify-plans`), staged constant
evaluation (`constexpr-staged-*`, `constexpr-for`), the safety analysis
(`mir-safety-analysis`) and the optimization coherence verifier's replays
(`coherence-*`). Regions nest, so a viewer's self time, not the sum of
totals, attributes cost; a region that runs many times (instance analyses,
staged evaluations) is best read as a count and a total.

### Work census

`gti build --verbose`, `gti run --verbose` and `gti test --verbose` end with one
line of per-body work for the whole command:

```text
gti: work: analysed 518 function bodies (284 generic instance analyses); lowered 151 functions to HIR; lowered 1142 MIR bodies in 13 program passes; checked 904 MIR bodies; emitted 173 LLVM functions
```

A second line, `gti: instances:`, counts effect-sweep and provider requests.
A request identifies a function, constructor, destructor or field initializer
and its concrete arguments. A repeated request uses the same key in the same
analysis, including across phases. Each analysis tracks up to 16,384 distinct
keys when reporting is enabled. Further unseen keys count as untracked.
Unique counts sum across analyses. Provider lookup counters distinguish
unavailable reuse, ineligible keys, cold lookups, failed validation and local
or session hits. These are events, so late demands can retry a lookup.
`demandFallbacks` counts restarts in complete analysis.

Three additional work lines split body counts between `macro`, `constant`
and `application`. `attempts` counts fresh preparations including retries,
`prepared` counts successful ones, `executions` counts evaluator entries
and `replays` counts reused answers. `prepareUs`, `executeUs` and `replayUs`
measure the corresponding intervals in microseconds, excluding nested
work counted in its own category. For macros, `memoryHits` and `proofHits`
distinguish resident programs from decoded proofs. `proofUs` measures the
probe and any restoration. `plans` and `images` count native lowering plans
and image compilations with `planUs` and `imageUs` reporting their costs.
Execution includes worker acquisition and transport. Caller checking
is outside these intervals. The LSP frontend
trace reports these categories for each request as `macroWork`,
`constantWork` and `applicationWork`.

The counts come from `gti/work_census.h`. They are process-wide and cover
every frontend the command ran, so staged constant and macro programs and
isolated body checks are included. A count rises when the work runs, whether
or not a later step reuses its result: a MIR body lowered in three program
passes counts three times, and a body the verifier starts on counts even when
a stored receipt answers part of the check. A body the verifier returns
without examining, because the lowerer already checked it in the same batch,
does not count. A build served from the cache reports zeros.

Elapsed time on a shared machine cannot separate a small saving from noise.
These counts are deterministic for one compiler, host and source tree, so a
reuse mechanism is judged by them: after an edit, the work should follow what
the edit can affect and not the size of the program.
`tests/project/rebuild_work_counts` holds a one-body edit to recorded bounds
that may only be lowered. The counts on an example are an illustration; the
bounds in that test are the record.

A consumer of compiled packages compiles their generic instances itself, as
rustc does. Its cache line also reports `compiled N non-generic package bodies
from source (file:line, ...)`: the functions, constructors and destructors of
dependency packages that it defined from source because the package did not
precompile them (the LLVM session counts them from the bodies it emits).
`gti-test --package` records that count per test and compares it between runs
([tests/ui/README.md](../../tests/ui/README.md#package-form)), so a change
that keeps more library code out of packages fails the daily slow tier.

### LLVM code generation units

`gti app.gti --codegen-units 8 --codegen-threads 4` splits machine-code
generation into eight ordered objects and uses up to four workers. Both options
are also available for project executable builds. Values range from 1 to 256,
and direct single-file compilation defaults to one unit. The default worker limit is the smaller of
the unit count and available hardware threads. `gti build --all` caps each
child's workers by the hardware budget divided by concurrent target builds.

Hosted LLVM project executable and test builds default to incremental compilation
with eight code generation units, or 16 at `-O2` and `-O3`. Use
`--no-incremental` to select whole-target code generation. An explicit `--codegen-units N` selects the specified existing
partition policy, and combining it with `--incremental` selects incremental
partitioning with that count. Library producers, compiled imports and build
reports retain their existing artifact modes by default. On an eligible
`-O0` build, GTI groups ordinary function definitions by source unit, assigns
generated functions deterministically, and places shared data such as failure
descriptors in a separate unit. With at least four units the entry source
gets its own code partition so changing it avoids emitting unrelated
dependencies. Builds using package partitions retain their dedicated
consumer and dependency groups. After resolving linkage and removing unused
declarations, each unit's LLVM input, producer, partition and configuration
identify its cached object. A hit skips the unit's LLVM optimization and
machine-code generation. An edited body or a changed field access in a caller
changes the actual input for that unit. Several source files can share a unit.
Private GTI functions in a hosted executable are named from the source module,
qualified declaration, concrete signature, and owner and function arguments.
Demanding an earlier overload or specialization can then preserve the names
used by unchanged callers. The module assigns distinct suffixes to colliding
names. The full LLVM input still determines reuse. Virtual adapters use their
dispatch-table slot. The backend discards temporary candidate metadata for
optimized dispatch before
partitioning at `-O0`. The published and imported native names retain their ABI.

At `-O2` and `-O3` each library unit publishes an immutable bitcode snapshot
after simplification, or restores it with its cached object. Application units
can start importing once all snapshots are available, while library workers
finish optimization and machine-code generation in their own LLVM contexts.
The driver still joins every worker and checks its result before linking.

On a target-cache miss, the loader still reads the graph. The frontend can
restore unchanged parsed function bodies from a project-local cache. It keys
each eligible unit on the compiler configuration, path, exact source bytes and
active token positions and kinds. Unsupported syntax and missing or damaged
receipts take the ordinary parser path. Annotated test builds use the current
declarations to construct the dispatcher on both cold and incremental builds.
The frontend snapshot retains the empty catalog slot for format compatibility.
The executable cache still stores the verified inventory for cache hits.

When an edit needs the ordinary frontend, the semantic checker processes the
current target. A clean incremental build also records the source digest of
each unit and a digest of all inputs outside eligible function bodies. The
parser supplies the body boundaries. Signatures, dispatch declarations,
templates, compile-time code, embedded assets and the import graph stay in
the shared digest. A change to that digest requires a fresh application check.

On a match, GTI walks the reverse import graph from every changed unit.
An interface and its implementations invalidate each other. The entry unit,
changed units and their transitive importers still contribute all their
declarations to HIR and MIR checking, including unreachable callers. Other
units can reuse the previous check of their unused declarations. The current
executable roots still demand every reachable instance. A matching checked
package entry can satisfy a demand without reconstructing its body. A private
compiler stamp authenticates the entire record. Tests, raw-pointer audits
and cache-disabled builds skip this unit-level shortcut. A test target can
still reuse the function records described below.

HIR can restore a body’s full-expression assignments when its current
value edges and ordered roots match a previous lowering. Value labels are
relative to the body's first value, so renumbering an unrelated body cannot
invalidate an otherwise identical assignment. Root selection and
cleanup obligations still use the current semantic model. Both the application
borrow check and executable MIR lowering can restore identical expression-boundary
queries from the previous build. This includes checks in imported application
bodies unreachable from `main`. Each pass schedules callees first and
limits effect refinement to recursive groups. The complete
application check still verifies the current program and its call contracts.
Across invocations, an incremental executable or test build on macOS or Linux
can also reuse the structural verification of a function body. The verifier
keys the proof on the lowered body and the callee facts its structural checks
consult. For checks imported from a verified package, the compiler matches
declarations and concrete instances by their source and checked arguments
even when the consumer numbered them differently. The verifier reconstructs
the current flow of borrowed values through
calls and storage. It can reuse a successful body-local borrow check when that
flow and its program queries match. The receipt covers the cleanup observation
policy, immutable static sources and static text destinations consulted by the
body. A change to a callee can invalidate its unchanged callers.
Whole-program lifetime and persistent-storage checks still run. The driver publishes proofs
only after a successful compilation. A bounded set of per-user stamps in the
system temporary directory ties each project record and its expression-boundary
facts to the compiler configuration that produced them. A missing, replaced
or damaged stamp sends the function through normal verification.
Verbose output counts restored function proofs and expression boundaries separately.

When a project builds a procedural macro program, independent MIR bodies can
use the same worker limit as ordinary project lowering and verification.
Checks still complete before interpretation and report in program order.
The interpreter runs the invocation once on the requesting thread.

Native execution first looks for a
[verified producer](semantic-analysis.md#reusing-a-verified-producer).
A valid proof can skip staging through verification. Source-built packages
and the application can share that work in one command. A reference to an
already owned package program preserves its storage identity. It cannot
authorize skipping verification if the proof is unavailable.

During staging, project builds on macOS and Linux can also restore a
procedural macro program from an earlier compiler process. The frontend checks the current
macro and its reachable helpers and constructs their HIR. The cache key covers
the checked HIR, admitted source bytes and parser tokens of its source
dependencies, type and borrow contracts, target and failure metadata.
For a `defined` condition the key includes the flag token and the value
resolved at its source position. Unresolved conditions cannot provide a
key. This does not enable restoring flags from compiled templates.
The driver binds the artifact digest and its input key to a separate private
per-user stamp for this compiler, entry and configuration. The interpreter
restores a bounded MIR representation and rebinds snapshot-scoped contracts
against the current semantic model. Seal-validation builds also rerun
failure metadata and whole-program MIR verification before interpretation. Edited
helpers, unsupported inputs, damaged artifacts and missing attestations take
the ordinary lowering path. If an incomplete closure previously failed to
lower, an authenticated retry hint can reschedule it while one of its actual
constexpr helpers is still pending. Checking resumes with current definitions.
Every invocation supplies its own token arena,
source locations, hygiene and execution limits. Verbose builds report
restored macro programs separately from body proofs. Each program has
four possible locations in the same 256-slot project store so unrelated
macros with the same initial bucket can coexist. Every location requires
a private stamp for the exact producer, input identity and payload.
For range-based loops the staged input key includes the generated
dereference's range owner and the roles of the lowered loop declarations.
The compiled template format continues to describe written loops only.

An unchanged source unit still participates in whole-application MIR
diagnostics. Its unreachable bodies can form indirect targets or provide
other facts used by diagnostics in a different unit. Reusing staged
dependency evaluations does not remove those bodies from diagnostic
coverage.

For a body-only edit the driver can reuse the output of an imported procedural
macro before staging its program. It authenticates a bounded table of results
with a separate private stamp. Its identity includes the compiler and build
settings, the application declaration environment and the full sources of
dependencies. An expansion from an editable producer additionally binds the
exact source digests of that producer and its transitive imports, including
interface and implementation peers. The current source graph determines this
closure. Only results from a successful diagnostic-free check are published.

An expansion can record package-relative file reads and absences in order
of first observation. The project keeps these expansion rows in a separately
authenticated table keyed by the declaration outline and build context, so
a target-wide asset change can preserve an expansion that did not read the
changed file. Before using that table, the parser checks the producer's
source, transitive imports, implementations and implicit prelude for macro
invocation sites, including bodies restored from syntax recipes. A helper or
initializer can already contain a value from a different expansion, whose
observations the outer macro cannot supply. A file-reading expansion with
a possible invocation or missing syntax evidence executes again. The ordinary
table for constants, program references and expansions without direct
observations retains the full target asset identity. Before replay,
the compiler resolves package identities in the current owner registry and
checks file content SHA-256 digests and absences in the shared macro input
snapshot. A hit records the host inputs and uses the ordinary shared byte
budget. A mismatch restores the snapshot before fresh execution. Observations
from a compiled library and paths under `build/gti/` stay on the execution
path, where the compiler can issue output-tree warnings.
A miss, damaged entry or disabled cache leaves normal evaluation in place.
The compiler budgets serialized expansions by their encoded size, independent
of its local cache for arena-backed results. Deferred rows reserve room in
the same bounded table as committed rows, and discarding a frontend attempt
releases its reservation. Replay still charges the original syntax and
execution costs. Verbose output counts reused expansions separately from
restored programs.

When invocation tokens change, a fixed dependency can retain a reference
to the authenticated program key and entry. An imported local module also
qualifies for program reuse when the authenticated outline covers its full
source and every transitive import, including implementation peers. The
entry unit and units with omitted bodies cannot participate in program
reuse. Only portable top-level calls can import a saved expansion. A
generated or nested call can reuse the program with its own tokens.
A reference is accounting evidence only. Even on a match, staging supplies
current HIR, failure metadata, contracts and layouts and verifies the
restored MIR before extracting a [procedural host unit](semantic-analysis.md#verified-procedural-host-units).
The compiler counts a dependency program replay only when that entry
actually runs successfully from a matching restored program. A damaged or
missing program takes the ordinary lowering path. Staging charges come
from the current preparation and execution receives a fresh input and arena.

Each use matches the exact authenticated invocation record and verifies
the restored program against the current analysis before execution, so no
frontend keeps an unverified program between calls. Verbose output counts
actual restorations separately from invocations. When an edited
build widens its set of callers or retries the whole program, each frontend
pass starts again from the previous build's authenticated records. An
abandoned pass cannot contribute results to its successor. The persisted
program reference stays eligible even if the analysis has already filled
its local syntax cache. When an edit temporarily removes a macro call,
the compiler carries forward the authenticated program link if space
remains after this build's entries. Reuse still requires a matching
outline, an authenticated program and the same declaration checks.

The same table can answer a call to an imported constant function or
constructor before lowering the evaluation program. The frontend first
selects the current overload and checks its availability. It keys each result
on that declaration, concrete type and value arguments, receiver, definition
availability and execution limits. Storage addresses, interpreter allocations,
unresolved arguments and nested staging stay on the fresh path. A changed
argument can invalidate one invocation without evicting its neighbors.
The table keeps at most 8,192 entries and 8 MiB of keys and values from the
current build and retained program links. Deferred publications reserve
capacity against both limits until committed or discarded. An expansion
can still fit in this table after the in-memory syntax cache fills.
Each saved expansion records
its first eight distinct source names once and uses local indices for
repetitions in tokens and origin spans. Other paths remain literal.
Decoding rejects unknown indices and charges each copied origin against
the allocation budget. Only the evaluation table format changes. Verified
MIR and package archives keep their existing encoding. The table contains
no borrow proofs for the caller.

GTI generates initial LLVM IR on a target miss, except for the functions that
[an edit leaves alone](#rebuilding-edited-functions). Debug information and
LLVM constructs requiring whole-module treatment keep the whole-module
pipeline, followed by machine-code unit reuse where supported. Optimized
builds are [divided differently](#optimizing-in-units).

Eligible native C, C++, Objective-C and Objective-C++ inputs, including those
from dependency packages, also reuse individual objects. Each key includes
compiler and environment identity, compile arguments, declared include trees,
and the discovered header and preprocessed contents. The object cache records successful compiler output alongside each object.
Verbose builds replay that output when restoring the object. An invocation
whose output names its temporary staging file runs again. Native
object reuse requires ordinary cache admission and is disabled for debug
information, instrumentation and build reports.

`--verbose` reports LLVM units and native source objects separately. On a
target-cache miss the linker consumes the complete ordered object set.
`--no-cache --incremental` performs the same partitioned build from scratch.
Explicit `--incremental` and `--codegen-units` keep eligible compiled
dependencies selected. These options control the requested target. Library
dependencies built for it retain their own single-unit policy.

The unit count and partitioner version enter the executable cache identity.
Worker count changes scheduling only. LLVM IR output remains the optimized
whole-program module. Compiled-scalar and embedding libraries and instrumented
builds require a single unit.

For split debug builds on Darwin, the driver collects the dSYM, then removes
the Mach-O debug map's temporary object paths from the staged executable.
LLDB finds the dSYM by UUID, and worker-count changes leave the executable
bytes stable. The cache fingerprints both symbol collection and stripping tools.

#### Optimizing in units

At `-O2` and `-O3` an incremental executable or test build divides the program
before LLVM optimizes it, as rustc does. Each unit then goes through the whole
LLVM pipeline and machine-code generation on a worker of its own.

- Unit zero has the program's data. Half of the others are for the application
  and the rest for packages and the standard library. Each half uses only as many
  as its size asks for, and a small program is all in one, so that LLVM sees
  everything. A hash of a function's
  name places it. A package's own functions go by the name of their source
  instead. A generic instance or closure belongs to the application if any
  of its type arguments does, so editing a callback leaves the library that
  calls it alone.
- A unit also holds a copy of each small function it can reach in
  other units, and the value of each small constant, so that LLVM can inline
  them and see what they do with a pointer. Size is the work left once locals
  are in registers, not counting paths that only a failure takes. Standard
  library code, generic instances and generated code have the larger limit.
  Only a unit with application code copies application functions.
- Anything else a unit refers to is declared, with the ABI it would have
  between two object files. The scalar-result rewrite happens before the
  division. Other changes of a function's signature only happen to functions that
  are internal to the unit.

The bitcode of a unit is the only input of its worker and the key of its
object in the cache. `src/compiler/llvm/optimized_units.h` states what it may
contain. An edit therefore rebuilds the units that define the function or hold
a copy of it. It can also rebuild a unit that gained or lost a private function
that others refer to. Names that the program numbers as a whole are replaced by
a digest of the source declaration or of the generated code. Copies and the
source locations of failures are numbered within the unit; unit zero has a table
of locations for each. Declaring something new does not disturb the rest.

An application unit imports library functions, as ThinLTO does: LLVM can inline
the copy, and otherwise calls the one in the library unit. The library unit says
what LLVM found out about each function and shares the body of each that is
small once simplified, so application units wait for that. The cache keeps it
with the unit's object. Copies in a library unit, and of application functions,
are internal. LLVM infers attributes for those, which the same unit needs.

rustc makes its copies from MIR that it already optimized. GTI has the complete
module in memory, so it chooses the copies from that and writes it to bitcode
once; each worker loads the bodies that its unit holds.

Virtual calls get their guarded direct calls before the division, with a limit
on the number in each unit. Each unit has its own copy of a dispatch table.
The address of an adapter, callback or text literal is the same in all units.

Debug information, instrumentation, emitted LLVM IR, libraries and explicit
`--codegen-units` without `--incremental` keep the whole-module pipeline.

### Rebuilding edited functions

After an edit to a program's own functions, a build compiles the functions that
the edit affects and links them with the rest of the last build. This
applies to project executables and test targets built by `gti build`,
`gti run` or `gti test` with the LLVM backend at `-O0`, incremental code
generation and the build cache. Debug information, instrumentation, build
reports, `--keep-cpp` and imported non-package `.gtilib` files turn it off.

**An edit with an error.** The last build found no error in any function, so a
new one can only be in what the edit redid, unless the edit changed what other
functions rely on. The build reports the errors of the incremental check itself
if all of them come from the semantic check of edited bodies, and if the facts
that callers take from each edited body are those of the last build. `--verbose`
then says `checked only N edited functions, because the program has errors`. The
record does not change, so the next edit is compared with the last build that
succeeded. Errors that borrow checking or lowering finds take the way below.

When the compiler cannot verify an edit from the previous build, it checks
the complete program, and only that final analysis reports diagnostics to the
user. For a failed incremental check, `--verbose` also identifies up to
three diagnostic codes or groups from the attempt, labelled
`incremental analysis only`. This explains why the compiler tried again
even if the complete build succeeds.

A macro expansion can call a function that the incremental build checks
on demand. While checking that declaration, the frontend suspends the
caller's active expansion and its resource counters. A macro written in
the callee gets the same budget it would have had if that declaration
were checked first. Returning to the caller restores its remaining budget.
Nested expansions within the caller still share its limits.

**Test targets.** Each suite keeps its own complete build. The driver compares
edits against the source the user wrote, before the frontend added the test
dispatcher. The frontend checks the current inventory and the compiler
regenerates the dispatcher and named-row wrappers. The count in `--verbose`
refers to edited source functions. A changed inventory, incompatible call
binding or raw-pointer audit requires a complete build. A filter chooses
which cases run and cannot hide a compilation error in another case of a
selected suite. Suites with a handwritten `main` use the same edit checks.

Both executable and suite records include all files their macros read or found
absent. The current observations must match the complete build. An edited
function that reads a new file requires a complete build. When unchanged
functions skip macro expansion, their validated file dependencies remain
part of the executable cache key. A system library that forces a fresh link
can still use application records. The linker must resolve it on each build.

**What a complete build leaves.** It defines each function weakly and saves a
record under `records-v1` in the build cache (`ApplicationRecords`). For each
source file, the record holds its digest, and for the program's own files their
text. For each function, it holds the native symbol and the *facts* that
callers rely on: the checked declaration, the storage that the function may
access, what its result may borrow, whether it can fail, and similar results
of checking its body. It also holds the program's warnings and the native
objects themselves. A checksum covers the whole record, and a record from
another compiler or configuration is not used. Environment variables that only
native tools read, such as `PATH`, are part of the keys of native objects and of
the executable, and not of a record.

Each generic instance, method, constructor, destructor and lambda has a row of
its own. Its name is a persistent identity: the declaration that it comes from
and the arguments it is made for, and for a lambda the place of the lambda
among those of its creator. A row also says what the body uses, so that an edit
finds the users of whatever it changes. For a function that calls or keeps a
callable that it is given, the row states that contract too: which parameter it
calls, with which types and how, and which function it hands it to. Callers
check their arguments against that and not against the body.

**What an accepted edit leaves.** The build merges the rows of what it redid
into the record, moves the places of everything else, and writes the result as
the record of the last successful build. The next edit is compared with that,
so several edits in a row need no complete build between them.

The application comparison includes the path of each persistent storage
access. Writing a sibling field or a different constant index can invalidate a
caller that holds a loan. Field and base identities must resolve across
builds. Dynamic indices remain unknown. When a ready thread-local slot could
suppress initializer effects, a flat summary cannot establish equivalence.
The driver rechecks callers instead. An initializer without persistent
effects does not need this restriction.

**What an edit affects.** `changedSource` parses the recorded and current text
of each changed file and matches functions by their declarations. Everything
outside function bodies must have the same tokens. Each surviving macro call
in a declaration must also have identical argument bytes, since a macro can
observe token adjacency. Functions are the same if their
tokens are, so a comment or other space in a body is not an edit of it. It only
moves what follows. The declarations in every branch of a compile-time
condition are matched, and only those in the active branch are redone. Text that a macro reads is compared byte for byte. The
build then compiles:

- each edited function and constructor, and every instance of it;
- every function that mentions the name of one that was added, removed or
  redeclared, or of an edited function that callers see into, because it is
  generic or `constexpr`;
- before checking, the callers of any edited definition for which the last
  build has native code but no comparable facts, following the chain until
  it reaches recorded facts or needs a complete build;
- after checking those, the callers of functions whose facts are no longer
  as recorded. After eight rounds the driver follows all remaining caller
  edges before one final check. A missing dependency or a change that still
  needs more callers requires a complete build.

A lambda in an edited function is compared by itself: its tokens, what it
captures, the types that its syntax leaves open, and the names it uses. One
that is unchanged is bound to its record. Its function is lowered again and
names it, but the lambda's body is not checked, lowered or compiled, and
neither is a generic instance made for it. In generic code this is done for
each instance that is redone, with the arguments that it is made for. The check
of the generic code by itself, before any instance, does check its lambdas.

A generic instance can be made for a lambda of a function that the build leaves
alone. The instance is then redone without that function: HIR lowering declares
the lambda from its record, which holds its signature, its captures and what
they let a caller do. It has no body in this build and keeps the identity that
the kept code calls it by. If the declaration does not match the recorded
contract, or the record cannot describe the lambda, the function that makes it
is redone too. That is so for a lambda that is async or that writes lifetimes.

An unaffected function is bound in HIR like a package function: its recorded
facts are installed and its body is neither checked nor lowered. An edited
function that the recorded program did not reach has no facts, so whatever
mentions it counts as affected. A direct call in a non-generic free function
can have a recorded HIR target. When declarations and the calling file are
unchanged, that target distinguishes same-named free functions. HIR lowering
copies the written name and position while the instance syntax is alive. A
function item supplied to a generic has its own use at the selection site.
If a changed contract has a generated use whose caller cannot be identified,
the compiler checks the entire application. Module headers
are never calls. Other references, including dispatch and macro expansions,
still conservatively count by name. When an unchanged function moves, the
build updates its failure table to report current lines. A function that embeds
a source line is checked and emitted again when the recorded observation token
moves to a different line. This applies when the compiler binds the location
to a written call in a separately replaceable function, including a location
passed as a caller-side default. The record says which lines a body reads, also
for a lambda, a generic instance or a call that a macro generates.

Some code depends on an edit without mentioning it by name. An instance that
has a lambda or a named function among its type arguments contains a call to
that code. The record of the instance covers it, so the instance is compiled
again only if what that code can do has changed. A class's dispatch table holds the
cleanup of its objects only if the program allocates any, so the record says
which classes have one; an edit that is the first to allocate a class is
compiled in full. Table slots follow declaration order, which no edit of a
body changes. A program that runs tasks on threads has its own rules for a
failed cleanup, so the record says whether it does, and an edit follows it. As a
final check, an unaffected or virtual function that now fails where it could not
before, or the reverse, makes the build compile everything.

**Dynamic targets.** A verified entry whose checks depend on the set of
implementations can be retained conditionally. A complete build records
every dynamic view, including empty ones, and its concrete implementations
through ordinary and structural bases. The identity includes the capture
layout of closures. MIR lowering marks a program in which the previous
build's bodies stand in for application functions as partial, whether or not
the entry is among the edited functions. Recorded code that is not compiled
again can still create an implementation the edited program never
instantiates. The edited program therefore assumes every recorded
implementation of a view it uses, with its recorded borrow fact, unless that
implementation is present. This assumption lives in the analysis's one
answer to which implementations a view may have: a view with a hidden
implementation has no known cleanup selection, a borrow query through it is
borrow-free only as an inventory dependency and only if every hidden
implementation is, and a hidden borrow carrier makes the view
inventory-dependent. The edited inventory then lists the assumed
implementations, so it covers the recorded one. A removed last
implementation is indistinguishable from a hidden one and stays assumed. An
edit that adds an implementation redoes the users of the interface if it can do
more than those recorded. A hidden
borrow-free implementation can still have an active destructor, so a partial
program treats dynamic cleanup as unknown.

A complete application record can retain a bounded HIR demand graph for its
executable and diagnostic roots. The graph records each distinct demand
between two instances once, persistent instance identities, class and enum
shapes, and owners whose source body cannot be established. It says which
instances are reachable, and repeating a demand does not change that. Demands
that a signature makes by naming a type are taken when discovery is over, so
they do not depend on its order. A declaration without an extent of its own,
such as an embedded file, is located by its name token. The graph's row limit
guards memory. A build that exceeds it records that fact, and `--verbose`
gives it as the reason for the full rebuilds that follow. Tests lower the
limit with `GTI_DEMAND_ROW_LIMIT`. On an edited build that
needs the recorded diagnostic implementations, the driver checks the unchanged
source and dependency inputs, compares every observed real root with its
recorded demands, and substitutes only the freshly checked body closures.
The executable and diagnostic shape sets must each agree with the complete
build. A signature-only function bound to the same application's verified
record retains its old dependencies only when that function was already
executable and has no separate diagnostic demands. The same holds for a body
that no edit of a function can change: one that an unchanged dependency's
record stands for, or a declaration without one. What such a body demands may
be unknown, so both programs must also reach the same set of them. A generated
constructor is attributed to its written class, whose owner, base and
field-initializer demands remain in the graph.

For a macro-generated lambda, the opening bracket can lack a written source
location. The compiler follows the HIR values that create the lambda through
any enclosing lambdas to a fully lowered declaration. Each step requires an
unambiguous creator, the same source expression, and a matching demand edge.
Naming a lambda type alone does not establish ownership. An unauthenticated
root, unresolved owner, changed shape, or unavailable proof causes a full
rebuild.

A concrete implementation can itself hold a shared owner of another
interface. After the graph proves both sets of shapes, the inventory
comparison includes the verified implementations of that inner interface
even if the edit omits them all. Every retained implementation must be
borrow-free before the comparison can classify the outer type as borrow-free.
A genuinely empty selection provides no such evidence. Both inventories
must still match their respective records. Ordinary borrow queries and
cleanup selection use their existing proof rules.

The independent pointer, storage, retention and adapter checks still apply.
The graph is not itself permission to skip a borrow check.

For source-input procedural macros, the record stores the opening braces that
the loader selected from resolved imports. Edit detection lexes both the
producer and the current source with their respective loader selections.
Selected grammar changes in untouched code, malformed captures and macro
arguments outside an edited body force a complete build. The edited body's
macro input is checked again by the ordinary frontend.

Every complete build also records, whatever its entry depends on, what
indirect calls and adapters reach without naming it: by persistent identity,
each function whose address the program takes, each function a native
callback or thread task adapter runs and each dependency lambda a pointer or
task runs, and by source name each application function whose body defines
such a lambda. For each address-taken lambda and dependency adapter the record binds its verified
storage effects to its persistent identity. An erased adapter can call code
whose effects change while the adapter keeps the same identity. Each present
adapter must still have matching evidence. The program is the reachable one. A body the previous build
did not reach is compiled again from source, so its addresses are seen
directly. An omitted indirect call keeps the storage effects its previous
build proved against the recorded targets. An indirect call in a body that
is compiled again, such as a new instance of a function pointer type's call,
assumes each recorded address-taken function as well as those it takes
itself. An edit that takes an address, or forms an adapter or a lambda pointer,
that the record does not list adds it to what is assumed, and one that stops
taking an address keeps the function assumed. If an edit lets a target use
storage that none of them could before, the bodies that call through a pointer
are redone. Such a call can always fail, so a target that starts to fail
changes nothing for them. The record keeps the storage that the lambdas each recorded
function defines can use, and an edit to that function is judged by it in the
same way. A static or a default argument takes an address inside a function
item's constructor, which these rules see like any other body. A target
cannot keep a borrowed argument: forming its pointer is rejected
(GTI-S2017).
`GTI_EDIT_COMPARE=1` (off by default) also analyses each accepted edit as a
whole program. It aborts unless the diagnostics, the inventory and the
verified MIR of every compiled body are equal, and unless the recorded data
that the edit links to equals the whole program's: static storage, the code
that initializes it before `main` and the dispatch tables. The inventory may differ only
by assumed implementations, and every function whose address the whole
program takes must be one the edit took or assumed. Bodies are matched by persistent
identity, and lambdas by their source. A function-item type names its semantic
declaration, which both analyses share. A cleanup field keeps its declaration
symbol even when local binding numbers change. Calls and callable signatures name
instances, which the comparison resolves by persistent identity.
`GTI_EDIT_COMPARE_DUMP=<dir>`
writes the two canonical texts of the first differing body there.

The comparison covers what the edit did not compile, too. It compares the
record that the edit leaves with the record of the whole program, in both
directions, and prints how many rows it let differ and why. And it compares the
MIR of each body that was kept with the MIR that the body had in the previous
whole program, apart from where the code is written: the edited program still
runs the older code, so the two must be the same. If the build reports the
errors of an edit without checking the complete program, the comparison checks
it and aborts unless it finds the same diagnostics.

An omitted lambda has no checked declaration to supply its effects.
The compiler keeps the indirect call boundary open when a previously
address-taken lambda or its pointer conversion is missing. For ambient
storage only, a complete build can prove that an address-taken lambda and
its transitive callees, including cleanup, reach no persistent storage.
When a pointer formation occurs only in the checked diagnostic program,
the producer records it before trimming executable MIR. That receipt binds
pointer and adapter formations to persistent body identities, records the
application source owner where one exists, and requires a complete,
unambiguous zero-storage closure. An application-owned lambda also needs
the executable owner's checked facts. Missing identities, unknown or
conditional effects, and unproved source ownership prevent the receipt.
The frontend projects recorded pointer targets and hidden implementations
onto each diagnostic and executable HIR prefix using that prefix's instance
tables. MIR lowering rebinds those assumptions after trimming to reachable
bodies. A target or implementation created only by a diagnostic suffix cannot
silently become an executable assumption, while an omitted reachable target
keeps the effects that the prior complete build proved.

During an edit, the storage checker still follows visible calls and requires
the named targets. The driver checks observed formations against the recorded
receipt, rechecks changed source owners and the storage effects of every
closure member that the edit compiles again, and requires the owners of all
others to remain unchanged. Those run as recorded, even where the partial
program sees too little of them to prove their effects.
An unproved edge or effect requires a complete build, which checks ordinary
unchanged project bodies as diagnostic roots. The usual inventory, adapter,
retention and failure checks still apply. This proof cannot close a call for
optimization or change what a library exports.

While checking a recorded edit, the compiler can defer inline overrides in
a verified package whose declarations have matching checked contracts.
This avoids walking an unused renderer from its virtual methods. HIR still
requests every virtual member when it instantiates the class, even when
the only call uses an interface. Virtual bodies remain ineligible for
native substitution.

**Linking.** The new object defines the affected functions strongly, so they
override the recorded ones. It refers to the recorded program's storage by
name, so that storage must be what the edited source declares, unless the
edited function declares it itself. The record describes each static, global and thread-local
datum as the backend lays it out: type, size, alignment, mutability, linkage,
thread-local mode, initial bytes and the targets of its addresses, and whether
code initializes or cleans it up. For thread-local storage it also has the
initializer's MIR. A datum's identity is its name and the function that
declares it. Before an edit is accepted, every datum that it sees must have
the recorded description. It does not see the statics of functions that it
leaves alone. Those keep their values, because a change of anything that a
constant can be computed from, such as a `constexpr` function, compiles its
users again. Any other datum that appears, disappears or cannot be described
makes the build compile everything.

The other data that the kept code names cannot disagree. Text literals are weak
symbols named by their content, so equal ones also keep one address. Bytes of
an embedded file are storage, and a changed file is an earlier reason to
compile everything. Constants of one body, base-class descriptors and generated
cleanup, relocation and callback functions are private to an object, which has
a copy for its own code. A dispatch table depends only on declarations, and its
entries lead to overridable functions; the record keeps what each selects and
compares it. The failure table is replaced whenever a line moves. The code that
initializes globals before `main` lies outside functions, and calls them by
name.

**What was redone.** `--verbose` counts the functions that an edited build
redid and reused, and says how many it redid needlessly. A function is redone
for a reason if its own code changed or something that it relies on did.
Anything else counts as needless, such as a body that has no record. That
includes a body which was only checked because a caller needed more than its
record says. `GTI_REDONE_FUNCTIONS=<file>` writes a table with a row for each
redone body: whether its reason is one of those, its kind, the reason, its name
and its place.

A macro, and a `constexpr` function that something may run at compile time, are
checked again without being compiled again. `--verbose` counts those that did
not change apart, as `checked N more to run at compile time`, whether or not a
constant ran them in this build, and the table marks them `compile time`. A
`constexpr` constructor that the last build checked is left alone like any
other. The evaluator takes its verified code from an analysis of its own. If it
needs the facts of the written body after all, the frontend repeats the request
with that body required.

**What a kept function declares for itself.** A function can declare static or
thread-local storage in its body. The record of its file states each such
variable: its place, name and type, whether it is text, and what a thread-local
initializer uses. An edited build declares them without checking the function,
so a record that names one can be read, and the storage effects of the program
include the initializers that it did not lower. An edited function's own static
storage is constant data. If an edit adds some or gives it another value, the
new object defines it, under the recorded name or a new one. No other body can
name it, not even a lambda of the function.

**The start of the program.** The code that initializes globals and the code
that calls `main` are weak definitions like any other body. They are redone, and
nothing else for them, if something that they call can fail now and could not
before, or the reverse, or if the program is the first to need native threads.

**Constants.** The record says which `constexpr` functions the constants of
each file ran, and where. An edit of such a function redoes the bodies with
those constants, also when the value comes out the same. If a macro may run the
function, or a declaration has the constant, the build compiles everything.
A saved result of an imported `constexpr` call does not say what it ran, so a
build that leaves a record works it out again if that may include functions that
an edit can change.

**Packages on this machine.** A dependency that is a folder on this machine is
part of what a user edits, so an unoptimized incremental build compiles it from
source with the program, and its functions have rows in the program's record
like any other. Two programs that share such a package each compile it. A
package that was fetched, or that the program asks for as a compiled library, is
built by itself first, and a change in it compiles everything.
`GTI_PREBUILD_LOCAL_PACKAGES=1` builds local packages by themselves too; the
tests of compiled packages use it.

**When the build compiles everything.** An edit is compiled in full if it
changes something outside functions, an import, an embedded file, a
dependency, or a name that a dependency might call back; if whether a virtual
function can fail changes; if it changes thread-local storage, or a type of
storage that is not the edited function's own; or if the affected functions
report anything other than a few warnings that depend only on one body.
Warnings about the program's storage or configuration are decided again by
every build. `--verbose` reports
`compiled only 2 edited functions` or `compiled every function, because …`,
which also names what keeps a build from having a record, such as optimization
or debug information.

The program behaves as a clean build does, but its bytes differ, because the
overridden functions stay in the file until the next complete build. A build
with `--no-cache` never uses a record. The `tests/project/edited_*` projects
cover the kinds of edit.

## Direct Mode

Executable requests explicitly require a compiler-selected global `main`
definition in the entry source unit. `ExecutableBuildRequest` enables this
policy, as does project `check`; it is diagnosed by the shared frontend as
`GTI-S2094`, not delegated to the native linker. Default library compilation
requests and direct/project emit-only modes remain valid without an entry.
Externally supplied native entry points are not a GTI executable contract.

Direct mode accepts one entry `.gti` source and remains manifest-independent.
Its source graph produces one whole-program backend artifact: a native object
from LLVM, or generated C++ and one native compiler invocation from C++.
`--backend cpp|llvm` selects the immutable executable backend. Without it
`defaultBackend(TargetInfo)` applies, which is LLVM on every target. The frozen
C++ backend exists only in toolchains built with `-DGTI_ENABLE_CPP_BACKEND=ON`;
elsewhere `--backend cpp`, `--std`, `--keep-cpp` and `--emit-cpp` are usage
errors. The LLVM choice emits native objects for the admitted shapes
documented in [backend architecture](backend.md#llvm-scalar-execution).
Unsupported required shapes report `GTI-B0003` before publication, without a
C++ fallback. `--std` and `--keep-cpp` are C++-only: without `--backend` they
select C++, and with `--backend llvm` they are rejected. Explicit emit modes
keep their dedicated backend entry points rather than accepting `--backend`.
Repeatable `-D NAME` options seed valueless GTI configuration flags
for the invocation. `--<limit> <n>` options set the per-request
[compile limits](#compile-limits) of the invocation over the defaults. Repeatable `-Wno-<group>` options (or the equivalent
`--disable-warning <group>`) add validated warning groups to the immutable
`CompilationRequest`; for example, `-Wno-unused-mut` suppresses `GTI-S2096`.
Accepted native arguments after `--` remain exact argv values; native
`-DNAME[=VALUE]` operands there are compiler arguments and do not define GTI
flags.

Backend source artifacts enter `NativeCompileRequest`, which applies the
selected C++ standard and generated-source floating-point policy before
linking. Backend object artifacts instead enter `NativeLinkRequest`: the
driver publishes the opaque bytes atomically, then links them with the same
target policy, declared native objects, ordered libraries/frameworks, and GTI
runtime without adding source-language or code-generation flags. The LLVM
backend produces these binary artifacts directly. Project requests use the
backend-aware object cache described below; direct requests remain uncached.
The shared native-argument policy rejects response files and recognized option
families that replace driver-owned output, executable build mode,
language/optimization, target, sysroot, or data layout. Raw Clang cc1/driver
mode escapes and an unjoined `-Xlinker` are rejected because their following
payload cannot be validated independently against that policy. Native argument
arrays remain a trusted escape hatch: the driver does not claim to classify
every vendor-specific ABI flag, and admitted arguments must not contradict the
resolved `TargetInfo`. The driver appends `-fno-fast-math` and
`-ffp-contract=off` after every forwarded argument, followed by the generated
artifact's `__gti_strict_ieee754=1` policy marker. On Apple hosts the final
link also appends `-Wl,-reproducible`, because Apple's linker otherwise
randomizes `LC_UUID` in its fast mode; equal inputs must produce equal output
bytes for serial/parallel build equivalence and cache verification. For the
same reason the staged link output keeps the final executable's filename
inside a unique staging directory rather than using a uniquely named staged
file, since the linker derives output-identity metadata from the output
basename. `TargetInfo` is resolved
before frontend entry and passed unchanged through semantics, optimization,
and backend generation. `--execution-profile single-threaded|concurrent`
selects its execution-profile fact; omission remains single-threaded. The
option changes frontend global/static policy and never infers runtime support
from native arguments. The direct CLI resolves that selection together with
the installed hosted runtime profile, so a concurrent standalone compilation
receives the same supported-target `threads` capability as project mode and
editor analysis.

The direct CLI currently selects `TargetInfo::host()`; it does not expose a
general cross-compilation option. Compiler-library clients can request another
supported normalized target for analysis, but the data-layout contract does
not configure a native compiler, sysroot, runtime, or linker for that target.
Project mode does select a target: see
[Cross Compilation](#cross-compilation) below.

### Structured build provenance

Successful direct executable builds may opt into a versioned JSON sidecar with
`--build-report <path>`. The output path participates in the same collision
checks as executable and generated-source outputs, must not alias a loaded
source or the producer executable (including through a hard link), and is
published atomically only after the driver has completed the native build and
provenance capture. Emit-only builds reject the option. The public driver
request/result types expose the structured record, and the driver owns the
sidecar format in both directions: verification reads a recorded report back
through the same schema, so the writer and the reader cannot drift apart. The
CLI owns path validation, atomic publication, and human presentation.

Source provenance is captured from the exact `SourceGraph` and
`SourceManager` snapshot returned by `SourceLoader`, before compilation inputs
move into the frontend. It records every consumed unit's role, canonical and
available logical/package identities, byte count and SHA-256 over consumed
text, entry and prelude roots, dependency edges, and dependency-first
compilation order. The driver reuses its source-identity projection; no report
consumer resolves imports again. Its aggregate digest uses stable logical
unit order, role and entry/prelude flags, consumed content size/hash, ordered
prelude roots, and sorted logical dependency edges. Canonical paths and
ephemeral source-unit identifiers remain explicit sidecar facts but do not
enter that relocation-stable aggregate; an external-path logical identity
remains path-sensitive by design.

When capture is requested, the real generated-C++ compile/link invocation adds
a driver-owned depfile and bypasses whole-program cache reuse so the report
always describes a performed invocation. The existing native depfile parser
selects only dependencies under the resolved runtime include root, and only its
`gti/...` subtree is classified, even when an installed toolchain shares that
include directory with other headers. The sidecar records those used headers,
the exact runtime archive input, their content hashes, the native compiler
executable identity, and exact native argv. Its runtime aggregate hashes header
kind/logical name and content facts plus archive content facts, while retaining
canonical paths only in the individual records. It does not claim which archive
members the linker selected.

Every build refreshes the compiler source identity from the source repository,
rather than freezing it at configure time: a 40-hex commit is paired with
`clean` or `dirty`, while unavailable Git state produces no commit claim. The
sidecar also hashes and identifies the producer executable supplied by the CLI.
This executable binding is independent of packaged `BUILD_ID` metadata and is
the fact benchmark tooling uses to verify that a sidecar came from the selected
`--gti` binary.

The current sidecar schema is 2. Beyond the facts above it records the
published executable's own content identity, captured from the final output
path after publication, and a `project` section that is `null` for a direct
build. Schema 1 records carry neither and are refused rather than partially
interpreted.

## Source-level Debug Builds

Direct compilation and executable project commands (`build`, `run`, `test`)
accept `-g` / `--debug-info`. `--no-debug-info` disables it; the last explicit
selection wins. Profiles accept the Boolean `debug-info` field, defaulting to
false in both built-in profiles. A CLI override wins over the profile. Debug
info is independent of optimization: use `-O0` for predictable breakpoints.
Metadata schema 15 reports `debugInfo` in each profile and resolved output plan.
Analysis-only `check` and MIR/native-header emission do not enable debug
output. Direct `--emit-cpp -g` emits mappings for a separately invoked native
compiler, which must also receive `-g`.

```toml
[profiles.dev]
optimization = 0
debug-info = true
```

```sh
gti build -g -O0
lldb build/gti/dev/<host-triple>/<target-name>
```

At the LLDB prompt, use the real source file and an executable statement:

```text
breakpoint set --file main.gti --line 12
run
frame info
next
continue
```

For a standalone program, `gti main.gti -g -O0 -o app` followed by `lldb ./app`
uses the same path. No generated C++ file needs to remain beside the binary.
LLVM debug builds expose source function names and supported parameters and
locals to the native debugger. Variable availability depends on the current
instruction and the compiler's verified locations. When a GTI callee uses a
hidden result destination, inspect the destination in the caller after the
assignment completes. See the [LLVM debugger contract](backend.md#llvm-target-layout-and-execution-abi)
for optimized-code and debugger compatibility limits.

The immutable compilation and native requests carry the debug policy; the
native command adds `-g` after forwarded arguments. On ELF toolchains symbols
remain in the executable. On Darwin, Clang's `.dSYM` bundle (or a `dsymutil`
fallback) is published beside the executable before link staging is cleaned
up. Keep the executable and matching bundle together. Rebuilds replace only a
GTI-marked bundle, refusing symlinks, unowned destinations, and loaded-source
collisions. Bundle publication is recoverable but not a transaction with the
separately atomic executable replacement. A non-debug build does not delete
an existing bundle; the debugger checks native UUIDs before using it.

Debug builds use the executable cache like any other build. Their artifacts
embed the loaded units' absolute paths (line directives, native DWARF, the
symbol bundle), so a debug build is keyed on those paths as well as on
logical names, and on Darwin on the `dsymutil` identity; a moved checkout is a
miss where a plain build would hit. A cache entry of a Darwin debug build
keeps a copy of the published `.dSYM` bundle with a digest over its files,
and a hit restores the bundle through the same owned-bundle publication a
fresh build uses. Debug builds are not promised byte-reproducible native
artifacts.
Schema-2 build reports add `debug_info` (absent in old reports means false);
the artifact fingerprint still covers the executable, not the `.dSYM` contents.
The benchmark harness accepts old and new non-debug reports, validates the
optional Boolean field, and rejects a source-debug policy it did not request.
`verify` reuses that recorded policy and compares it, rather than silently
rebuilding without source mappings. Debug artifacts can still report native
byte differences. Raw native `-- -g` alone is not the GTI source-debug option.
An explicit debug-info override on `verify` is also compared, not ignored.
Syntax, ownership, LSP analysis, and runtime behavior are unchanged.

## Project Mode

`build`, `run`, `test`, and `install` accept `--backend cpp|llvm`. Each profile
may set `backend = "cpp"|"llvm"`, and an explicit command-line choice overrides
the selected profile. With neither, C++ retention (`keep-cpp` or `--keep-cpp`)
or an explicit `--std` selects C++, and otherwise LLVM applies. A profile that
selects C++ in a toolchain without the C++ backend fails with `GTI-B1005` at the
profile. The immutable build plan carries that
choice into the same executable driver used by direct mode, including parallel
`--all` children. LLVM intermediates use `.gti.o`, never `.gti.cpp`. C++
retention and an explicit `--std` are rejected for an explicitly selected LLVM
plan. Backend selection is not a frontend analysis policy; `check` and
emit-only commands do not accept the executable-backend override. The project
cache keeps C++ and object artifacts under separate schemas, so a cached build
from before the default changed is never restored for the other backend.

Metadata schema 15 exposes profile/output `backend` and output
`generatedArtifact`; the compatibility `generatedCpp` field is empty for LLVM.
Native C/C++ dependency objects and consumer-approved package build commands
still join the normal native link and cache identity. GTI-authored host build
programs use the effective backend too: an unsupported LLVM build program
rejects rather than silently generating C++. LLVM host-program compilation uses
the exact executable cache. The older script-output state does not identify
transitive GTI, backend or runtime inputs, so an LLVM host program's output is
reused only when its state also records the content digest of the exact host
executable that produced it; any other host program reruns. Command build
programs retain their existing declared-input contract.

Project compilation releases completed semantic analysis contexts on a
background thread. The project driver drains that queue before returning from
the command, while those contexts' process-wide dependencies still exist.
Clients that do not start background release destroy contexts in place.

### Raw pointer audit policy

Direct compilation and project `build`, `check`, `run`, `test`, and `verify`
accept `--raw-pointer-audit=off|warn|strict` (also a separate value operand).
The default is `off`. A project profile may select the same policy:

```toml
[profiles.dev]
raw-pointer-audit = "warn"
```

An explicit command-line choice overrides the selected profile, including an
explicit `off`; duplicate or unknown choices are rejected. `build --all`
forwards the override to every child. `run --no-build` rejects it because no
analysis takes place. Direct mode remains manifest-independent.

Findings located inside the standard library are not reported to an
application by default: the audit still analyses library bodies, because
application provenance flows through them, but a finding there describes the
library's own implementation (see the raw-pointer language document). A
profile opts in with `raw-pointer-audit-library-findings = true`, and
`--raw-pointer-audit-library-findings` / `--no-raw-pointer-audit-library-findings`
override the profile on the same commands. The choice is part of the project
model identity and the build provenance, so a cached artifact is never reused
across the two reporting policies.
The selection governs the requested GTI target. Approved `build.gti` host
tools retain their independent fixed compilation policy, including audit
`off`; changing the target's audit mode does not reinterpret a build script.

This policy selects compiler-owned optional raw-pointer auditing, not the
mandatory type, constness, unsafe-context, checked-borrow, or ownership rules.
`warn` publishes demonstrated violations, potential violations, and incomplete
analysis as distinct warning groups. `strict` promotes those findings to
errors at the frontend boundary, after the same analysis; warning suppression
cannot hide a strict error. Neither mode supplies optimization authority or
proves that foreign pointers are valid.

The immutable `CompilationRequest`, resolved profile/plan and read-only
`ProjectFacts` carry the same enum into the frontend. The mode joins project
model and executable cache identity; an `off` artifact cannot satisfy a
`strict` request. Unchanged-policy cache hits keep the existing no-warning-
replay contract; use `check` or `--no-cache` for fresh diagnostics. Metadata
schema 15 includes the additive `rawPointerAudit` field on profiles and plans.
Build-report schema 2 includes `raw_pointer_audit` (older reports imply `off`)
and the additive boolean `raw_pointer_audit_library_findings` (older reports
imply `false`); `verify` replays that policy unless explicitly overridden and
compares it as a separate provenance fact. The benchmark and compile-time
harnesses decode build reports with an exact key set, so every additive report
field must also be admitted in `scripts/benchmark_compare.py`.

The implemented manifest path discovers `gti.toml`, parses schema version 1,
resolves executable and test targets, profiles, declared cross-compilation
toolchains, and structured native inputs (including declared C and C++
sources), and produces immutable `ProjectBuildPlan` values. `build`, `check`,
`run`, `test`, `clean`, `metadata`, `new`, and `init` are implemented. `check`
stops after the frontend; `run` executes one executable target through exact
arguments and inherited streams;
`test` deterministically plans every test target or one named test and
builds selected suites as independent whole programs in target-name order. A build
failure stops the command; a runtime failure is recorded while later tests
continue, and the command returns the first failing process status after the
summary. `build` and `check` can explicitly select either kind, while `run`
rejects a test target and points to `gti test`. `clean` removes only a validated
tool-owned subtree. When a package has one executable plus test targets, that
executable remains the default for `build`, `check`, and `run`. `metadata` is
read-only.

Annotated test targets compile one suite, then execute each semantically selected
`[[test]] void` function in a separate captured child process. The driver retains
the sorted test catalog from compilation and verifies its digest on whole-program
cache hits. Each record stores a qualified function name and an optional
`/label` suffix. The reader preserves the exact UTF-8 label, including spaces,
and applies the same label rules as semantic analysis.
Test mode is a distinct cache input. The reusable `runTestSuites` driver owns
selection, the bounded scheduler and result accounting; the CLI owns options
and presentation. Legacy test executables with `main` and no annotated functions
execute once, using their target name as their test identity.
When more than one target is planned, `--filter` or `--skip` can exclude an
entire suite before its build. After resolution and binding generation the
driver loads the current source graph and parses declarations in the entry
package. A bounded lexical cache lasts for this command only. It compares
current file bytes and configuration before reusing shared inputs. Discovery
follows active branches and namespace scopes, preserves row labels
and uses the target name for a legacy entry point. The runner's selection rules
apply to these names. A fully excluded suite contributes its inventory and
skip reasons even in JSON and list modes. Its bodies are not type-checked,
its procedural calls are not evaluated and its executable is not needed.
Load or parse errors, ambiguous catalogs and possible matches take the
ordinary build path. No stored catalog or previous executable can establish
exclusion. A partially selected suite still compiles as a whole. Use unfiltered
`gti test` to validate every suite. Single-target commands always use normal
build discovery.

In human mode these legacy programs inherit stdout and stderr, preserving their
stream routing and existing coloured Passed/Failed target status. Their streams
may interleave with concurrent children when `--jobs` exceeds one. JSON mode
captures legacy output so stdout remains a stream of report events. Reusable
driver callers capture both forms by default; `inheritLegacyOutput` opts into
the human CLI policy without changing deadlines or process-group ownership.

`gti test --filter <text>` selects qualified names by case-sensitive substring;
`--exact` requires equality and a filter. Repeated `--skip <text>` exclusions
apply after the filter. `--list` builds/discovers the selected suites and lists
selected tests without launching them. Empty selections fail unless
`--allow-empty` is explicit, including in list mode. `--jobs N` bounds concurrent
test children (default one); suite builds remain sequential. Results are streamed
in completion order; single-job runs retain target/declaration order. The first
failing status always follows stable target/declaration order, independent of
completion order. All selected tests continue after a child failure. CLI observers
consume and release captured output after each completion, rather than retaining
all suite output in memory. Reusable driver callers may retain it explicitly
through the default `retainOutput` option. Metadata remains in declaration order.

The per-child monotonic deadline defaults to five minutes. `--timeout Nms|Ns|Nm`
overrides it; `0` explicitly disables it. The POSIX process owner creates a new
process group, polls all active children, and kills the entire group on timeout
before reaping the child. On ordinary completion `waitid(WNOWAIT)` observes the
exit without releasing the child's identity; group cleanup then precedes the
final reap, so a recycled PID cannot receive that cleanup signal. The caller
must retain exclusive wait ownership; external reaping or SIGCHLD auto-reaping
is unsupported, and observed lost ownership fails without signalling the
released numeric ID. The group is also terminated on ordinary completion so
background descendants do not escape the test lifetime. Descendants that
explicitly detach into a new session/group are outside this boundary; process
isolation is not an operating-system sandbox. Timeout status is 124 and forced
termination does not promise source destructor cleanup. Normal GTI panic cleanup
is unchanged. During execution the CLI records SIGINT/SIGTERM (and broken report
pipes) in scoped signal handlers; the driver stops admission, kills/reaps active
groups, and reports an incomplete run with status 128+signal. Unstarted selected
cases do not receive fabricated completion records. Uncatchable parent death is
outside this guarantee. Launch setup/exec failure uses a close-on-exec handshake, distinct
from a program returning 127; signal status is derived from `waitpid`, not
inferred from an integer exit value. Capture seek/size/read/premature-EOF/close
errors produce driver diagnostics and runner errors, preserving available output
and genuine nonzero child statuses; an otherwise successful child becomes status
74. A valid empty capture still passes. Windows currently rejects bounded isolated
execution explicitly; the shipped macOS and Linux platforms implement it.

`--format json` emits UTF-8 JSON Lines exclusively on stdout; human build
progress and diagnostics stay on stderr. Every event has `schema_version: 1`.
`suite_discovered` records the target and every discovered test with `selected`
and `skip_reason` (`filtered`, `skipped`, or null). `test_started` records each
launch attempt; `test_finished` records its target/name, status (`passed`,
`failed`, `crashed`, `timed_out`, `runner_error`), exit code, optional signal,
duration, captured output and optional diagnostic. A failed launch is a completed
runner error. Assertion/panic failures and ordinary nonzero exits are `failed`;
the runner does not infer an assertion category from status 70. Invalid UTF-8
output bytes become U+FFFD; valid Unicode and embedded control bytes are escaped
without allowing extra events. Completion events follow observed completion
order and are identified by target/name, not line position.

`run_finished` includes discovered, selected, started, completed, passed, failed,
crashed, timed_out, runner_errors and skipped counts, plus `list_only`, `complete`,
exit_code and diagnostic. `skipped` includes all discovered-but-unselected tests.
For execution, complete requires one start/completion per selected identity and
consistent terminal counts; failure outcomes still constitute completed runs.
Listing is explicitly complete with zero launches. Invalid catalogs, unexpected
empty selections and build/resolution failures produce incomplete nonzero
summaries. Argument parsing errors precede the event protocol. Output-stream
failure returns nonzero even when all selected tests passed. These records
establish runner completion,
not proof against a compiler silently miscompiling both a test and its checks;
independent compiler conformance oracles remain necessary.

Named `[[test("label", arguments...)]]` rows are lowered to fresh zero-argument
AST wrappers beside the annotated function, in its source unit and namespace.
The parsed-unit cache remains immutable; only branches/namespaces containing
rows are rebuilt. Each wrapper deep-copies its written input expressions and
carries its exact annotated declaration and public `qualified_function/label`
identity. Normal semantics resolves calls, types and ownership; the frontend
checks that overload resolution selected the annotated declaration. HIR/MIR and
LLVM consume ordinary checked calls, not a separate test execution path. Case
arguments remain runtime expressions and listing performs no setup. Generated
wrapper names avoid every source identifier in the graph; only public case
identities enter discovery, filtering, JSON reports and the existing digested
build-cache catalog. Duplicate identities are rejected.

After expanding named cases, the frontend walks the active namespace
declarations of the suite's package. It maps each public case name to its
qualified function or generated row wrapper. The compiler builds an ordinary
GTI dispatcher from that map in the entry unit. The dispatcher and the
written bodies go through semantic analysis together. The semantic model
determines which functions are eligible and must confirm the entire mapping
and the generated entry point before lowering. This avoids a second semantic
pass for discovery, including on a first build or after a test is renamed.

If discovery is ambiguous or the proposed dispatcher cannot be verified,
GTI can check the written program without that dispatcher to preserve source
diagnostics. Legacy suites with a written entry point and no annotations
keep that entry point. Editor analysis can discover cases without generating
an executable entry.

The generated entry is local to the compilation. Test builds load the
standard owned-argument units for its hosted argv adapter. Only the
compiler-generated entry can resolve the selected package's annotated
declarations by semantic identity across unit and module visibility
boundaries. Ordinary user code retains its normal visibility rules.
HIR and MIR use the existing entry, call, verification and cleanup paths.

The cost model is one GTI/native build per suite and one process launch per
selected function, including normal hosted argument ownership and capture of
that child's output. Successful cases do not enter the panic path. Isolation
intentionally repeats global initialization and teardown; process-local state is
not shared between cases. The initial dispatcher compares qualified-name selectors
once per child. No test-specific runtime, extra worker thread, or exception
mechanism is involved. The parent polls a bounded set of child handles.
Ordinary non-test builds skip test discovery entirely. Build/run comparisons
must retain equivalent process isolation.

The verified hosted `ReturnEntry` adapter preserves returned integers in
0..255 and maps every other integer to status 1, after invocation cleanup.
Consequently, a test returning a nonzero failure count such as 256 cannot be
reported as passed because the host truncates its process status. The defined
runtime-failure status remains 70.

The driver supports an infallible LLVM `library` target. A target must declare
`linkage = "shared"` and at least one
`[[targets.<name>.exports]]` table mapping an exact qualified GTI function to
an explicit C symbol. `ProjectTarget`, `ProjectBuildPlan`, `ProjectFacts`, and
`CompilationRequest` retain that policy and all declaration spans; the build
plan's model identity canonicalizes export rows by public symbol. Its planned
output uses the target platform's library spelling inside a fresh immutable
generation directory. A library build uses the normal selected-backend
pipeline and one loaded frontend snapshot; it needs the LLVM backend, which is
the default on macOS arm64 and Linux x86_64 and `--backend llvm` elsewhere. Unsupported targets,
fallible closures and the C++ backend reject. A host
loads the printed library path and compiles against its adjacent generated
header. Library targets cannot be run/tested as executables.

The embedding SDK now separates generation from publication:
`generateLlvmEmbedding` produces a matched native object, generated header and
exact public-symbol list from one lowered program. `publishEmbeddingLibrary`
in `gti_driver` links that object with the PIC runtime through the existing
native command machinery. On macOS arm64 and Linux x86_64 it emits an explicit
export allowlist and requires all native references to resolve. A new immutable
generation directory containing only the library and header is atomically
published after linking succeeds. Publication uses an exclusive rename, so an
existing destination also rejects when it was created while the linker ran.
Hosts may retain an older loaded generation while building another. Native
failure removes private staging artifacts without replacing an existing
destination. The project driver uses this same publisher to stage a complete
generation before exposing it. Its `embedding-v1` cache extends the existing
LLVM/toolchain identity with linkage, ABI and exact export requests, checks
both object and header payloads, and restores a complete new generation on a
hit. Missing, changed or non-regular companion files invalidate the entry.
Reports include the library plus `embedding_header` path/size/SHA-256; report
capture retains the existing real-invocation cache bypass. Report replay ignores
only the SDK-generated object/export-map locations within its private link
directory; user operands, linker policy and artifact/header content remain
compared. Debug generations include the matching native symbols, collected
before removing the link object and restored on cache hits. `gti clean` removes
managed generations. Hosts remain responsible for ending use before cleanup
or unload. This workflow covers infallible exports. Verify fallible exports
and installed or editor consumers separately where applicable.

The selected consumer profile supplies [build conditions](../language/programs-and-targets.md#62-target-and-configuration-selection)
to all participating modules. The same settings reach native C, C++ and
Objective-C++ compilation and dependency discovery. `GTI_BUILD_PROFILE` is a
quoted string and `GTI_BUILD_OPTIMIZATION` an integer. `GTI_BUILD_DEBUG`,
`GTI_BUILD_RELEASE`, `GTI_BUILD_DEBUG_INFO` and `GTI_BUILD_TEST` are defined as
1 only when true. These are compiler definitions for native sources. Build
scripts retain their existing environment and argument protocol.

Native tables and matching platform fragments accept an explicit allowlist.

```toml
[[package.native.platforms]]
os = "macos"
cpp-sources = ["native/tools.mm"]
forward-defines = ["TRACE_UI"]
```

Each active name in the owning package's combined allowlist adds `-DNAME=1`
to its C and C++ source commands. The driver checks the resolved program flags
before source-local directives. Inactive names add no argument. Names must be
ordinary configuration identifiers outside the reserved `GTI_BUILD_` namespace.
An application's own package, profile and target native tables compose. Each
dependency uses its own package native table and matching fragments. Lists do
not propagate between packages or contribute linker arguments. Cache and
compiled project library identities include the build selection.

The top-level `[build]`, selected `[profiles.<name>]` and selected
`[targets.<name>]` tables accept `defines = ["DEBUG", "FEATURE"]`. Names must
be ordinary GTI identifiers; all scopes use one parser that sorts and
deduplicates flags while retaining each selected declaration span. The
effective set is the union of selected-package and transitive-dependency
`[build]` flags, the consumer's selected profile and target flags, and repeatable
project-command `-D NAME` values. Unselected targets/profiles, dependency
target/profile flags and unrelated workspace members do not contribute.
`ProjectWorkspace` collects package flags, and `composeProjectConfigurationFlags`
combines scoped inputs for both immutable build plans and read-only
`ProjectFacts`, so check, build, metadata and editor analysis share that policy.
Flags remain program-wide, not private to their declaring package; source
`#undef` still applies in load order. These are additive valueless switches;
there is no manifest undefinition or automatic `DEBUG` flag for the dev profile.
The driver also publishes declared flag names from all consumer profiles and
targets. Source loading uses this separate set only for `GTI-S2075` typo
diagnostics: a dev-only switch remains known but false in a release build.
Dependency target/profile names do not enter this declaration set. Both active
and declared sets participate in frontend/build cache identities, and immutable
compilation requests preserve them through build, check and editor completion.
The effective set is immutable in every
`ProjectBuildPlan`, participates in its model identity, and is passed through
the shared frontend request. Metadata schema 15 reports that effective `defines`
array beside each target/profile output plan.
Editor profile selection uses these same facts: `gti_lsp` consumes the named
profile selected by `settings.gti.profile`/initialization options, or the normal
driver default when none is selected. Defines, execution model, raw-pointer
audit and warning policy change together without invoking a build.

`gti build --all` builds every declared target of the selected package for one
profile, including compiled libraries. Both target discovery and child builds
respect `--offline` and `--locked`. Each target is delegated to a child
`gti build <target>` invocation carrying the parent's resolved options, so
every target remains an independent whole-program build; `--jobs <count>`
bounds how many children run concurrently (defaulting to the host's hardware
concurrency, clamped to the target count). Children start in deterministic
target-name order and the parent replays each child's captured output in that
same order, so output and diagnostics are byte-stable regardless of
scheduling. A failing target does not stop the remaining targets; the command
reports each failure and returns the first failing target's status in name
order. Serial (`--jobs 1`) and parallel builds produce byte-identical
artifacts. `--all` rejects an explicit target selection and `--emit-mir`.
For a single target, `--jobs N` bounds concurrent MIR function lowering,
body verification, native dependency probes and C/C++ object compilations.
The default uses up to four jobs. MIR caps each group at four workers to bound
scratch memory. `--jobs 1` keeps these phases serial. LLVM machine-code generation
has its own `--codegen-threads` limit. Each native child
writes separate staging files. The driver consumes their results in source
order so linking, cache identities, and diagnostics are deterministic.

Package, target, and profile names have portable artifact identity: reserved
device names and case-fold collisions are rejected before filesystem mutation.
Generated C++ and declared native objects live beneath the driver-owned hidden
`.gti-intermediate` directory, so a target named `intermediate` remains valid.
Managed builds require the declared project trust root itself to be a real
directory and reject symbolic links in every output-directory component and at
an output leaf; generated C++, native objects, executables, and cache payloads
publish from unique sibling staging paths rather than following a leaf link.

`new` and a source-creating `init` scaffold the implemented owned-argument
entry form, `int main(int argc, std::vector<std::string> argv)`, with the
required standard string and vector imports. `init` continues to preserve an
existing regular entry source rather than modernizing or replacing it. An
explicit `gti init --git` additionally initializes a standalone Git repository
at the package root and writes the canonical GTI `.gitignore`, which ignores
the root `/build/` subtree. The option refuses existing `.git` or `.gitignore`
entries rather than modifying user-owned version-control state. Git follows
the dependency tool convention (`GTI_GIT`, then `git`); a failed invocation
rolls back the manifest, entry source, ignore file, source directory, and Git
metadata created by that scaffold operation while preserving pre-existing
files and directories. Repository-location Git environment overrides are
rejected before any mutation, including empty overrides; `-C` alone does not
isolate Git from inherited repository settings. The driver reserves the exact
missing `.git` directory before invocation and rolls it back only when that
reservation succeeds, never treating a preflight absence as deletion authority.

`gti format init [directory]` is the bounded formatter-configuration scaffold.
It defaults to the current directory, requires an existing real directory,
refuses filesystem roots, symbolic links, and an existing `.gti-format`, and
writes the compiler-owned default configuration. It does not discover or
modify a manifest and does not format source files.

`gti format [--check] [path...]` formats source files through the driver's
`formatSourceFiles`, using the LSP's formatter and each file's nearest
`.gti-format`. It does not read a manifest: the paths (the current directory
by default) select the files. Its discovery, atomic replacement and exit
statuses are specified in
[formatting.md](formatting.md#command-line-formatting).

Selected `.c` inputs are compiled by a separately resolved C compiler into
staged objects beside the generated C++ intermediate. Selected `.cpp`, `.cc`,
and `.cxx` inputs follow the same managed-object path using the resolved C++
compiler, profile/CLI C++ standard, optimization, include paths, and native
`compile-args`. C objects precede C++ objects, and all declared-source objects
precede the runtime and manifest libraries in the existing final C++ link
invocation. Each successful object atomically replaces its prior intermediate;
a failed source compile preserves any prior object and executable and retains
the generated C++ for diagnosis. C compiler selection is `--cc`, then `GTI_CC`,
then `CC`, then `cc`; C++ compilation and final linking use `--cxx`, then
`GTI_CXX`, then `CXX`, then `c++`.

### Compile limits

Per-request compile-time limits (constant-evaluation steps and call depth,
macro nesting and expansion, `constexpr for` elements and copies) are
implementation quantities with guaranteed minimums; their language contract,
defaults and largest settings are in
[static semantics](../language/static-semantics.md#3112-implementation-limits).
The same configuration table also carries `error-limit` (default 20, zero
means unlimited), which bounds errors per frontend analysis rather than work
per constant evaluation. See [diagnostics](diagnostics.md#analysis-error-budget).
`CompileLimits` (`include/gti/compile_limits.h`) holds one value per limit, and
one table there names each limit's manifest key, flag, minimum and maximum, so
the command line, the manifest, help text, identities and reports cannot drift.

Direct compilation and project `build`, `check`, `run`, `test`, `verify` and
`install` accept `--<limit> <n>` or `--<limit>=<n>` for every limit, for example
`--constexpr-steps 4000000`. A project sets the same names in one top-level
table:

```toml
[limits]
constexpr-steps = 4000000
constexpr-depth = 1024
```

Precedence is command line, then the root package's `[limits]`, then the
defaults. The root package is the selected package (a workspace member when
one is selected), and its table configures the whole compilation, including
dependency sources and compiled-library dependency plans. Like the consumer-owned
`[build]` permissions, a dependency's `[limits]` table is parsed and validated
with its manifest, so the package stays valid as a root, but is never applied
to a consumer and produces no diagnostic when valid. Direct mode remains
manifest-independent and approved `build.gti` host programs keep their fixed
default compilation policy. Except for `error-limit`, which also accepts zero,
a value is a decimal integer from 1 to the limit's
largest setting; anything else is rejected rather than clamped. A repeated
flag, a missing count or an invalid count is a usage error (exit 64). In a
manifest, an unknown key is `GTI-B1001` with a nearest-name hint, a non-integer
value or a non-table `limits` is `GTI-B1004`, and an out-of-range value is
`GTI-B1005`, each at the offending TOML span.

The immutable `CompilationRequest` (`compileLimits()`), the resolved
`ProjectBuildPlan` and read-only `ProjectFacts` carry the resolved value into
`FrontendOptions::limits`, which the frontend passes to semantic analysis and
every worker analyzer; gti_lsp and completion use `ProjectFacts::compileLimits()`
for the open file's project, so an editor reports the same exhaustion as a
build. The resolved limits join the project model identity, the executable
cache identity and the frontend's semantic cache context (preamble and
instance-analysis reuse), so no artifact or cached analysis crosses limit
settings. Build-report schema 2 records them as the additive `compile_limits`
object (older reports omit it); `verify` replays the recorded limits unless the
command line overrides one and compares them as a separate provenance fact.

### Objective-C++ bridges

`cpp-sources` also accepts exact `.mm` paths for a selected macOS target.
These are foreign Objective-C++ translation units: the same immutable
`NativeCppCompileRequest` supplies the C++ standard, optimization, include
scope, target/SDK policy and arguments, while both object compilation and
dependency preprocessing explicitly select `-x objective-c++`. The generated
GTI translation unit and final link stay ordinary C++. Manifest resolution
rejects a selected `.mm` on another OS with `GTI-B1401` at its source path;
unmatched platform fragments remain inactive. Approved build-script outputs
accept the same extension and reject an unsupported target with `GTI-B2005`.
The low-level executable build API checks root and dependency-group sources
too, before frontend or filesystem work. The selected C++ driver must support
Objective-C++ and the requested Apple SDK; GTI does not substitute another
compiler or download SDKs.

No separate Objective-C runtime/ownership model exists in GTI. The bridge
exposes existing C-compatible `extern "C"` symbols and owns all Objective-C
objects, autorelease pools, exceptions and retained-resource cleanup itself.
Frameworks use ordinary structured `frameworks` link operands. ARC is not
enabled implicitly: an application may explicitly supply `-fobjc-arc` through
`compile-args`, which also reaches its ordinary C++/generated translation
units (Clang accepts it without changing their language). Such opaque flags
retain the existing conservative cache bypass and dependency-package argument
restrictions. This first slice does not add `.m`, Objective-C type import,
message syntax, ARC manifest policy, or non-Apple Objective-C runtimes.

Without opaque flags, `.mm` participates in the existing exact source,
preprocessed translation-unit, depfile/header and framework-link identity.
Language selection is deterministic from the declared source extension and
identical for discovery and compilation; a `.mm` cannot reuse a `.cpp` cache
identity. Native compile failures retain the same prior-object/executable
preservation guarantees. `objective_cpp_bridge`, `driver_pipeline`, and
`project_model` cover the runtime, argument, cache and target boundaries.

### Cross Compilation

`gti build`, `check`, `run`, and `test` accept `--target <triple>`. Omitting
it selects the build host, so an existing manifest and an existing command
keep working unchanged. An explicit triple is parsed by the compiler's own
`parseTargetTripleResult`, so project mode and `gti bindgen` share one
spelling vocabulary; a malformed or unsupported triple is a usage error
(`64`), and a triple GTI can name but cannot lay out is a
toolchain-configuration error (`78`). The resolved `TargetInfo` reaches
`ProjectBuildRequest` in place of `TargetInfo::host()` and flows unchanged
through the shared analysis configuration into semantics, optimization, and
backend generation. `gti build --all` forwards the selection to each child
build. `gti metadata` still reports the host target.

A target that is not the build host must be declared:

```toml
[toolchains.aarch64-unknown-linux-gnu]
cxx = "aarch64-linux-gnu-g++"          # required
cc = "aarch64-linux-gnu-gcc"           # needed for C unless --cc supplies it
sysroot = "/opt/sysroots/aarch64"      # optional
native-target = "aarch64-linux-gnu"    # optional; emitted as --target=
```

The table key is normalized through the same target vocabulary, so
`[toolchains.aarch64-unknown-linux-gnu]` and `[toolchains.arm64-unknown-linux]`
name one entry; declaring both is `GTI-B1901` rather than a silently ordered
choice. A key that is not a supported triple is `GTI-B1900`. Selection
compares only the OS, vendor, and architecture; the data layout always comes
from the resolved build target. Entries are sorted by declared spelling for
deterministic identity. The selected package owns the declaration, and a
workspace member falls back to the workspace root package.

`cxx` is required, because a declared toolchain that named no compiler would
fall back to host discovery and link host objects into a cross build.
`cxx`, `cc`, and `native-target` must be an executable or triple spelling
rather than an option (`GTI-B1902`). `sysroot` is either an absolute path,
taken as an explicit machine-specific declaration, or a package-contained
relative path resolved against the package root; either way it must name an
existing directory (`GTI-B1903`). `cc` is optional, and a build that actually
compiles declared or composed native C sources without either a declared `cc`
or an explicit `--cc` override is rejected with `GTI-B1905` rather than
reaching for host `cc`. Unknown fields are rejected by the shared manifest
field validator (`GTI-B1001`).

The rule is fail-closed: `gti build`, `run`, and `test` for a target that is
not the build host, with no matching `[toolchains.<triple>]` entry, fail with
`GTI-B1904` naming the missing table. Host tools are never substituted,
because the published executable would be built for the wrong target and no
later stage can detect that. `gti check` is deliberately exempt — it stops
after the frontend and compiles nothing native — so any supported target can
be analyzed without a declared toolchain. `gti run` and `gti test` execute
the produced program on this machine, so they reject a non-host `--target`
as a usage error and point at `gti build --target` instead; GTI models no
runner or emulator.

Configuration precedence for the native compilers is the manifest's general
rule: an explicit `--cxx`/`--cc` first, then the declared toolchain for the
selected target, then the existing `GTI_CXX`/`CXX` and `GTI_CC`/`CC`
discovery order. A declared toolchain outranks those environment variables
because they describe the host.

The resolved sysroot and `native-target` become one driver-owned
`NativeTargetPolicy` carried by the plan's native inputs. It is emitted as
`--target=<native-target>` and `--sysroot=<path>` ahead of every forwarded
native argument and every input, on the final whole-program link and on each
declared C and C++ object compile, including the cache's dependency-discovery
probes. `native-target` is separate from GTI's normalized triple on purpose:
a target-prefixed cross compiler already knows its target and must not be
told one, while a multi-target Clang must be. GTI cannot verify that the
spelling agrees with the selected target, so it is an explicit declaration in
the same sense as a native argument vector. These two options are exactly the
ones every user-supplied native argument vector rejects, so the driver is
their only source.

The selected triple and the resolved toolchain join the project model
identity, and the target policy joins the whole-program cache key alongside
the target OS, vendor, architecture, and complete data layout that the key
already carried. A host build and a cross build therefore cannot share a
cache entry, and changing the declared compiler, sysroot, or native triple
invalidates one. The sysroot contributes path identity rather than content:
it is a platform SDK tree, covered by the same explicitly non-hermetic
toolchain boundary as implicit system headers. Output already lives under
`build/gti/<profile>/<triple>/`, so artifacts for different targets sit
beside each other.

The installed GTI runtime archive and runtime headers are still discovered
once for the host toolchain. A cross link therefore needs a runtime built for
the selected target, supplied through the existing `GTI_RUNTIME_LIBRARY` and
`GTI_RUNTIME_INCLUDE` overrides; the manifest does not yet select them per
target.

### Recorded Provenance And Verification

`gti build [target] --build-report <path>` records the same structured sidecar
in project mode, through the same driver capture path as direct mode, and adds
the project facts a direct compilation has no concept of: the resolved package
name and version, target name and kind, profile name, selected target triple,
and the project model identity that produced the effective request. Capture
bypasses whole-program cache reuse exactly as it does in direct mode, so the
record always describes a native invocation that was actually performed. The
option builds one executable: `--emit-mir` and `--all` reject it, and `check`,
`run`, and `test` do not accept it.

`gti verify --build-report <path>` reproduces a recorded project build and
reports what no longer matches. It reads the record, re-resolves the package,
target, profile, and target triple the record names from the current
directory, rebuilds with capture, and compares the fresh record against the
recorded one. Selecting the recorded triple rather than the build host is what
makes a cross build verifiable: a record naming a non-host target resolves that
target's declared `[toolchains.<triple>]` table and fails closed when the table
is absent, instead of silently reproducing the build for the host and reporting
the mismatch as a divergence. The recorded report is only ever read;
verification cannot repair its own evidence.
Because the record names the selection, `verify` refuses a contradicting
target, `--package`, `--profile`, `--release`, or `--target`; host toolchain
and resolution
options (`--cxx`, `--cc`, `--offline`, `--locked`, `--no-cache`, `-v`) and the
build overrides that a recorded invocation may have used (`-O`, `--std`,
`--execution-profile`, `-D`) remain available. A direct-mode record is refused:
its sidecar does not describe the option surface needed to reissue that
command.

Comparison is by content identity, not by path. Source units and runtime
headers are matched on their logical identities, so a workspace that moved
compares equal when its content did not change, while an application include
outside the package keeps its path-sensitive external identity. Every recorded
identity is compared: the producer executable, the compiler source identity,
each source unit and the relocation-stable source aggregate, the project
selection and model identity, the native compiler executable, the native argv,
each runtime header, the runtime archive, the runtime
aggregate, and the produced executable's bytes. Divergences are reported one
per fact, naming the subject, the compared field, and the recorded and rebuilt
values, and the command exits 70. Two native argv operands are normalized
before comparison because the driver generates them fresh for every
invocation: the staged link output after `-o` and the build-report dependency
file after `-MF`. Every other operand, absolute paths included, compares
exactly, so verifying a relocated checkout reports the paths that moved.

**What a successful verification proves.** The current tree, built by this
compiler on this host, consumed exactly the recorded GTI sources and toolchain
materials, issued the recorded native command, and produced a byte-identical
executable. Artifact bytes are compared deliberately: comparing inputs alone
would accept a rebuild that silently produced different output, and the
driver's determinism work (including `-Wl,-reproducible` on Apple hosts) is
what makes byte equality a testable claim rather than an aspiration.

**What it does not prove.** It is not a hermeticity proof. The
non-hermetic boundary named for the cache applies unchanged: implicit C++
standard-library and platform SDK headers are treated as stable for an
unchanged native compiler identity, and they are not hashed. It does not
attest that the recorded build ever happened on another machine, that the
recorded compiler binary is trustworthy, or that a byte-identical executable
behaves identically under a different kernel or loader. Declared native C/C++
sources, their headers, and their per-object compile commands are not yet
enumerated as separate report facts; their effects are checked through the
project model and the final executable bytes, so verification does not prove
identical native-input traversal when different native inputs happen to
produce the same artifact. A divergence in
artifact bytes with no divergence in any recorded input is exactly the signal
that something outside the recorded boundary moved. Verification also proves
nothing about a build it cannot reproduce: an unresolvable package, target, or
profile, or a build that no longer completes, is reported as a failure rather
than as a match.

### Bindgen Imports

A package may declare `[bindgen.<alias>]` tables:

```toml
[bindgen.counter]
header = "native/counter.h"       # required, package-contained
namespace = "counter_ffi"         # optional GTI namespace
include-dirs = ["native/include"] # optional, package-contained
defines = ["COUNTER_STEP=2"]      # -D for the import's preprocessing only
undefines = ["COUNTER_TRACE"]     # -U likewise

# Opt-in import policy (C-07); every entry joins the model identity.
allow = ["counter_*"]                 # import only matching declarations
deny = ["counter_internal_*"]         # never import matching declarations
rename = { counter_open = "open", counter__impl = "CounterImpl" }
array-returns = [{ function = "counter_all", count = "count" }]
```

`allow`/`deny` patterns are an exact name or one trailing `*`. An excluded
declaration still resolves uses exactly like a system-provenance one.
`rename` gives a declaration a usable GTI source name. A renamed function
retains its original C symbol through `[[link_name("...")]]`; types and
constants continue to replace their source spelling directly. Portable
assembler labels use the same function metadata. `array-returns` declares the
pointer-plus-count contract a C header cannot state, emitting
`[[c_array(count)]]` after the planner validates the language's rule. A
configured entry that matches nothing is reported.

During `gti build`, `check`, `run`, and `test`, the driver generates GTI
declarations from the header with the same pipeline as `gti bindgen`
(one Clang preprocessing pass resolving the full include graph with line
markers preserved, then the in-process importer applying provenance-based
import policy) into
`build/gti/bindgen/<package>/<alias>/bindings.gti`, published atomically
through a staged sibling. The declaring package's sources reach them as
`import alias.bindings;`: the generated file declares `export module bindings;`
and explicitly exports the imported declarations. Its directory is a synthetic
package source root with a registered `bindings` module, joined to the declaring
package by an ordinary alias edge, so
resolution, visibility, and cache identity follow the existing package
mechanism and the alias shares the dependency-alias namespace (a collision
is a manifest diagnostic). Every package in the resolved graph generates its
own imports; aliases do not leak to dependents. The read-only project-facts path
registers these same synthetic owners without generating files or fetching
dependencies. Before generation, resolution reports the missing artifact and
asks for `gti check` or `gti build`; after generation, editor analysis uses it.

Direct `gti bindgen` accepts `--module net.http`. Without that option it derives
a valid module name from the output file stem, or the header stem when writing
to stdout, replacing punctuation and protecting reserved names. Distinct output
names can therefore coexist in one direct compilation. Project bindgen pins the
registered name `bindings`; namespaces remain an independent API choice.

Imported enums retain the selected native integer family and evaluated values,
including unsigned high-bit flags and supported 64-bit ranges. See
[enum representation](../language/native-c-interop.md#imported-enum-representation)
for the current reader profiles and ABI-option boundary. Existing handwritten
`int32_t` arguments may need an explicit conversion after regenerating older
bindings; that type change corrects the native declaration, not GTI's conversion
rules. The runnable `examples/native-enum-bindings` project exercises this path.

Callback-slot imports likewise preserve pointer depth: a native `Callback*`
must regenerate as a slot pointer, not a callback value. Function typedefs,
text-storage aliases and fixed-array aliases use the same importer in direct
and manifest modes; see [composable typedef imports](../language/native-c-interop.md#composable-typedef-imports)
and `examples/native-callback-slots`. Release identity invalidates stale
generated files when these import rules change.

Generation is deterministic and keyed: a `bindings.key` sidecar hashes the
preprocessed translation unit (which captures every transitive header
fact), the ordered options, the resolved target triple, and the GTI release
identity, so an unchanged import is reused without re-running the importer
while any header, option, target, or toolchain change regenerates. The
generated unit then participates in the whole-program cache as ordinary
loaded source, and the declared import joins the project model identity.
Import `defines` scope to the import's preprocessing only; native
compilation of declared C/C++ sources keeps its own `c-compile-args`
authority. Clang selection follows `GTI_CLANG`, then `clang` — bindgen
requires Clang specifically. Editor analysis of a package import whose
bindings have never been generated reports an unresolved import until the
first project build or check.

Project and direct modes construct the same `CompilationRequest` and
`ExecutableBuildRequest`. `CompilationRequest` carries the normalized initial
configuration flag set alongside target and source-graph inputs. A manifest
describes package/target policy; it does not replace `SourceGraph` or flatten
GTI visibility.

In-process coordinators passing the same `FrontendReuse::parses` through
`CompilationRequest::withFrontendReuse` also share the compiler's
[checked integer return cache](semantic-analysis.md#application-return-reuse).
Separate CLI processes start cold. No build record, package format or object
selection rule changes.

### Workspaces And Local Source Dependencies

Manifest schema version 1 accepts a bounded local package graph:

```toml
[package]
name = "game"
version = "0.1.0"
# source-root = "src" # optional; this is the default

[dependencies]
math = { path = "../math" }

[workspace]
members = ["packages/game", "packages/math"]
```

`[targets]` is optional. A package with neither declared targets nor a
discoverable program or library root can still supply source modules.
Selecting such a package for `build`, `check`,
`run`, or `test` produces a focused no-target diagnostic; it remains valid as
a dependency.

A workspace root is itself a package and lists canonical member roots. Loading
each member or path dependency must produce the same canonical package root as
the directory declared by the owning manifest; a `gti.toml` symbolic link cannot
redirect package ownership elsewhere. Commands run inside a member select that
member; commands at the root select
the root package; `--package <name>` selects any root/member package
explicitly for build/check/run/test/metadata. Package names are unique across
the graph under portable case-fold identity. The resolver loads
members and recursively declared local dependencies, rejects nested workspace
declarations, duplicate canonical dependency roots, duplicate names, missing
source roots, and package cycles before target selection or compilation. It
never performs network access.

Workspace builds share `<workspace>/build/gti`; member artifacts live below
`packages/<package>/...` so equal target names cannot collide. The cache is
shared but its model and source identities include the complete sorted package
graph, dependency aliases, package versions, and package-relative unit paths.
Standalone package layout remains unchanged. `clean` resolves the workspace
when possible and removes that shared managed subtree; if a manifest is broken,
it preserves the older recovery behavior and cleans only the nearest literal
package subtree.

`CompilationRequest` carries immutable `PackageSourceRoot` values produced by
`gti_driver`. `SourceLoader` remains the only source dependency resolver. In a
project compilation, `import math.add;` resolves `math` through the importing
package's direct dependency aliases and `add` through that dependency's module
map. The selected interface remains ordinary untrusted GTI source. Transitive
aliases do not leak, and quoted imports cannot cross an owning package boundary
to bypass the manifest edge. Direct mode receives no package graph and therefore
rejects package imports without consulting nearby manifests. GTI `#include` is
rejected with `GTI-I0014` and does not load a dependency. An immutable source-owner
registry gives packages, generated bindings, and the configured toolchain the same
containment and public-map rules; compiler trust remains a separate provenance fact.

### Source Module Registration

Project resolution discovers source modules under `[package].source-root`
(`src` by default). Leading `export module name;` declarations supply interfaces;
leading `module name;` declarations supply private implementation membership.
Filenames do not determine logical names or namespaces. This discovery applies
to the root package and declared dependency packages alike; direct single-file
compilation remains manifest-independent.

The compiler lexer reads a small prefix through the leading declaration for
discovery, using the same header parser as source loading. It extends that
prefix when a comment, token or UTF-8 sequence crosses a read boundary; it does
not read a large unused body into memory. An unused module body is not parsed,
checked or lowered. Directory traversal and implementation order are sorted,
and overlapping roots do not duplicate files. Within each selected root, hidden
entries, `build` directories, directory symlinks and nested packages are not
traversed. Explicit roots can select contained hidden/generated directories or
directory aliases, but cannot cross a nested package boundary. Source
file symlinks must stay inside their owning package. A missing default `src`
directory is allowed for projects using explicit paths elsewhere.
One discovery pass remembers the result of each ancestor manifest probe for
siblings, including canonical file aliases. The next resolution probes again.
A nested `gti.toml` remains a package boundary even when it is a broken
symlink; a damaged child manifest never makes its private sources part of the
parent package.

Optional settings customize discovery; they do not enable it:

```toml
[module-discovery]
roots = ["src", "generated"]
exclude = ["src/core/windows", "src/experimental.gti"]
```

Roots replace the default and must be existing package-contained directories.
Exclusions are package-relative file or directory paths, not glob patterns;
they apply before module membership is collected. `roots = []` selects fully
explicit registration. Excluding a file symlink excludes that entry, without
excluding its independently discovered target or requiring that target to exist
or belong to the package. Exclusions also work through contained directory
aliases used as explicit roots. Unexcluded file links still undergo all package
and duplicate-file checks. Platform/backend folder names have no implicit meaning:
select the desired roots/exclusions or explicit implementation lists before
building. This first implementation does not add conditional discovery tables.

All discovered interfaces enter the package's public module map; only their
explicitly exported declarations become visible to consumers. Private
implementation files never become independently importable public interfaces.
Discovery cannot cross a nested package boundary or grant a dependency new
aliases. Saved header changes, file creation/removal and implementation
membership changes are reflected on the next project resolution and in its
model/cache identity. Loaded source bytes retain their existing cache checks.

Source packages can also declare explicit selections independently of file layout:

```toml
[modules]
main = "src/api.gti"
geometry = "src/geometry_api.gti"
```

Each key is a dot-separated sequence of non-reserved GTI identifiers. The
`std` prefix is reserved for the configured standard library (`import std.vector;`).
Dotted TOML keys must be quoted, for example `"net.http" = "src/http.gti"`. Each value is a package-relative
path to an existing regular `.gti` interface. Canonical paths must remain inside
the package, including through symlinks. Duplicate physical files, portable
case-fold name collisions, invalid names/types and missing paths are rejected
by manifest loading. The frontend additionally requires the file to begin with
`export module` using the registered name. Paths need not be under `source-root`;
an explicit selection wins over discovered interfaces with that exact name.
Without an explicit selection, duplicate interfaces and portable case-fold name
collisions are errors. An explicitly registered file is not also discovered
under another name; the frontend still checks that its header matches its
registration. For example, the selected geometry interface is:

```gti
// src/geometry_api.gti
export module geometry;
export namespace geometry {
  int answer() { return 42; }
}
```

The owning package writes `import geometry;`. Consumers write
`import dependency.geometry;`, using their declared dependency alias. The
shorter `import dependency;` selects the dependency's `main` module. An
exact local-name/dependency-alias-prefix collision is an error. For example,
`import net.http;` is ambiguous if both local module `net.http` and direct alias
`net` exposes module `http`; directory structure never resolves that ambiguity. Only direct
dependency aliases resolve; re-exporting declarations never leaks aliases.
Direct compilation remains manifest-independent and can write a relative
quoted import instead.

An optional table selects bodies separately from interfaces:

```toml
[module-implementations]
geometry = ["src/geometry_impl.gti"]
```

Each key must name a discovered or explicitly selected interface. Values are arrays of existing,
package-contained, relative `.gti` file paths. Duplicate physical registration,
interface/implementation overlap, non-files and symlink escapes are rejected.
An implementation begins with `module geometry;`, matching its registered
interface name. An explicit list replaces automatic implementation discovery
for that module, including when the list is empty. Its interface is implicitly available through shared module
identity; imports are still required for other dependencies used by its bodies.
Importing the registered interface automatically loads these files, including
when it is reached through a dependency package. Unused module registrations
do not load bodies. Consumers gain no visibility into implementation helpers.

Registration names, paths and order participate in project-model identity;
loaded implementation bytes participate in source keys, reports and editor
snapshot invalidation. Private implementation roots are traversed before the
entry root in deterministic registration/discovery order, with their own
ordinary source dependencies first. Existing initialization/lifetime rules
still apply. No implementation file needs
to be imported directly by a consumer, and no independently linked GTI object is added.
Direct mode still does not discover a manifest: use explicit source edges or
project mode for registered implementations. `examples/window-factory` is a
runnable project illustrating this arrangement: its factory and private concrete
types share the `window` module across three registered implementation files.
`examples/module-discovery` demonstrates the same shared module identity with
one interface and two implementation files discovered without either table;
`module_discovery_runtime` owns its runnable and cache-invalidation coverage.

`ProjectPackage` and immutable `PackageSourceRoot` values carry these maps;
`SourceLoader` owns language resolution. Registrations are part of project
model identity, while interface bytes and import/re-export edges participate in
source cache keys and build-report provenance. The LSP receives the same
read-only facts and does not fetch or build module artifacts. This adds no
binary modules, BMI files, stable ABI, or separate-compilation promise.

Dependency packages compose their package-scope native inputs into every
dependent build as isolated per-package groups. Structured contained inputs
compose — include directories, C and C++ sources, the C standard, library
directories, link files, libraries, frameworks, and platform fragments
selected against the resolved target. Argument vectors do not compose except
for validated `-D<name>[=<value>]` and `-U<name>` macro definitions from the
compile-argument fields; any other compiler argument and any linker or raw
argument on a dependency is rejected with `GTI-B1606` anchored at that
dependency's declaration, because an opaque argv from a transitive package is
an untrusted injection surface. Each group's include directories and macros
scope to that group's own declared sources only: they are never applied to the
root package's native sources, another package's sources, or the generated
whole-program translation unit. Group library directories and link operands
append after the root package's own, in deterministic
dependents-before-dependencies order (reverse postorder over the dependency
graph). The GTI runtime archive is the final link input, after every operand
and every argument forwarded after `--`. Order-sensitive linkers such as GNU ld
search an archive only for symbols that are already undefined, so this order
lets native objects, libraries and forwarded sources call runtime functions or
replace runtime definitions, as Apple's ld64 always allows. Target-scope native tables on a dependency do not compose; they apply
only when that package is built directly. Dependency native groups now use the
same scoped dependency-discovery and exact-input cache contract as root native
inputs; a group is not by itself a cache bypass. Unmodeled inputs retain the
conservative bypass rules in [Whole-Program Project Cache](#whole-program-project-cache).

### Package Metadata In Source

`import std.package;` exposes `std::package::name` and `std::package::version`
as immutable `constexpr std::string_view` constants. They contain the exact
name and version from the resolved owning package's `gti.toml`, including
prerelease and build suffixes. A dependency sees its own metadata, not the
selected application's. These constants require no runtime environment lookup,
file access, allocation, or build script. A manifest change invalidates the
relevant compiler/build cache identities.

The driver passes the resolved name and version in source-owner descriptors;
the source loader materializes an owner-specific ordinary module. The frontend,
MIR, LLVM backend, and editor then use ordinary constant declarations and module
visibility. Generated metadata text cannot be replaced by an editor overlay or
a file at its internal path. The installed `std.package` entry is a discovery
marker; the public module is materialized only in a package compilation.

Direct compilation without resolved package metadata rejects the import with
`GTI-I0012`; it does not search for an ambient manifest or invent a version.
`std.package` is an explicit import, not part of the portable `import std;`
aggregate. This does not add `#if package.version` conditions or version ordering.

### Approved Package Build Scripts

A package that must configure or compile an upstream native library may declare
either a GTI build program or an exact external host command, plus its complete
contained input set. The GTI-authored form is the preferred package surface:

```toml
[package.build-script]
source = "build.gti"
inputs = ["vendor/upstream"]
```

The external-command form remains supported for existing packages and for
tools that are more naturally maintained in another language:

```toml
[package.build-script]
command = ["python3", "build.py"]
inputs = ["build.py", "vendor/upstream"]
```

The selected application owns the trust decision for dependency scripts. A
dependency cannot approve itself:

```toml
[build]
allow-build-scripts = ["gti-glfw@0.1.0"]
```

Each `allow-build-scripts` entry directly authorizes the script owned by
that manifest `name@version`. Source pinning remains enforced independently
by `gti.lock`. A selected root package may run its own script because selecting
that package is already an explicit trust action.

For a registry dependency, `gti add` can record a separate
`[build].allow-transitive-build-scripts` approval in the selected project's
manifest as an array of inline tables. One prompt lists the script owners across the direct dependency's
resolved closure, including its own script if it has one. GTI records the
dependency alias, the requesting package's exact source and the scripts'
exact sources. These include the registry package names, versions, archive
checksums and metadata checksums verified against `gti.lock`. The approval
covers the dependency while its script sources match exactly. It never
applies to new scripts or changed pins introduced by a lock update. The
requesting package's source records what was reviewed but does not limit the
approval: a new release of the direct dependency that runs the same scripts
needs no new review. The approval governs only what runs on the build host,
and any script a release adds or changes appears in the request itself.

`gti fetch` reconciles approvals after it writes or confirms the lock. It
records the newly locked direct dependency in an approval whose scripts are
unchanged, so a dependency bump is ready to build after one fetch. When
scripts are new or changed, a terminal fetch shows the same review as
`gti add`; a noninteractive fetch leaves the approval unchanged and says
which dependency needs review. `gti fetch --locked` edits nothing.

Commit the updated `gti.toml` and `gti.lock` together to carry the approval
to other checkouts of the project. Declining the prompt or adding from a
noninteractive session still records the dependency and lock. A build
with unapproved dependency scripts reports `GTI-B2002` before running any
package script. Run `gti fetch` or `gti add <package>` in a terminal to review
its current locked request. If an earlier approval differs, GTI lists the
previous and current pins before asking again.

Exactly one of `source` and `command` is required. A source path must name a
contained `.gti` file and is automatically part of the content cache inputs.
The driver compiles it as an ordinary hosted GTI executable for the build host,
using the installed standard library/runtime and host C++ toolchain; the
package's requested target still governs the native artifacts it publishes.
Compilation diagnostics retain `build.gti` source locations.

A script that exits successfully without writing `GTI_BUILD_OUTPUT` contributes
no native outputs; the driver records an empty manifest for cache validation.
No explicit `publish()` call is needed in that case. The manifest requirements
below apply only when the script supplies an output manifest.

Build programs run dependency-first, with the package root as their working
directory, through exact argv execution rather than a shell. The driver exports
`GTI_BUILD_PACKAGE_DIR`, `GTI_BUILD_OUT_DIR`, `GTI_BUILD_OUTPUT`,
`GTI_BUILD_HOST`, `GTI_BUILD_TARGET`, `GTI_BUILD_PROFILE`, `GTI_BUILD_JOBS`,
`CC`, and `CXX`. The driver also supplies `GTI_BUILD_PACKAGE_NAME` and
`GTI_BUILD_PACKAGE_VERSION` from the script-owning package, for both external
and GTI build programs. `GTI_BUILD_OUTPUT` must be written as TOML with `version = 1`
and may declare `include-dirs`, `c-sources`, `cpp-sources`, `library-dirs`,
`link-files`, `libraries`, and `frameworks`. Paths are relative to
`GTI_BUILD_OUT_DIR`, must remain inside it, and must name existing files or
directories. C and C++ source extensions and native names are validated before
the outputs enter the resolved package-native group.

`<std/build>` is the source-defined API for GTI build programs. Their entry
point uses the normal owned argument form, checks `argc == 11`, and creates a
`std::build::context` with `std::build::context_from_args(argv)`. The context
exposes the output manifest, package/output directories, host/target facts,
profile, parallelism budget, and selected target C/C++ compilers.
`context.package_name()` and `context.package_version()` expose owned immutable
strings copied from the driver-provided environment by `context_from_args`.
The eleven-argument entry protocol is unchanged; direct context construction
accepts optional name/version arguments, defaulting to empty strings for older
callers. A GTI build program may also import `std.package`; both interfaces
refer to the script-owning package. Environment lookup failure is reported by
the existing `expect` failure path; absent metadata outside a driver invocation
produces empty context fields.
`std::build::command` constructs and executes one exact argument vector without
shell parsing. `std::build::outputs` records include directories, C and C++
sources, library directories/files/names, and frameworks, then `publish`
writes the versioned output manifest consumed by the same validation path as
an external command. Scripts that only run a tool can return its exit status
directly; they do not need an empty `outputs` object or a publication call.
Existing malformed or unreadable manifests still fail validation.

```gti
import std.build;
import std.string;
import std.vector;

int main(int argc, std::vector<std::string> argv) {
  if (argc != 11) { return 64; }
  mut std::build::context context = std::build::context_from_args(argv);
  mut std::build::command configure = std::build::command("cmake");
  configure.arg("-S");
  configure.arg("vendor/upstream");
  configure.arg("-B");
  configure.arg(context.output_dir().view());
  int32_t status = configure.run();
  if (status != 0) { return status; }

  mut std::build::outputs outputs = std::build::outputs();
  outputs.link_file("lib/libupstream.a");
  return outputs.publish(context);
}
```

### Build dependencies

A GTI build program may import packages listed in the package's
`[build-dependencies]` table, which takes the same registry, path and pinned
Git forms as `[dependencies]`. A library can then ship the code a build step
needs, and each consumer's program stays a few lines:

```toml
[package.build-script]
source = "build.gti"
inputs = ["app"]

[build-dependencies]
routes = "^0.1.0"
```

```gti
import routes;

int main() { return routes::generate("app", "generated") ? 0 : 1; }
```

Build dependencies are resolved, acquired and recorded in `gti.lock` with the
rest of the graph; registry versions are unified with ordinary dependencies
of the same package. The build program sees only its build dependencies and
their ordinary dependency closure: its own package's `[dependencies]` are not
imported into it, and packages reached only through `[build-dependencies]`
never join a program, library or native group of the package being built —
importing one there reports an unknown alias (`GTI-I0012`). The program and
its imports compile from source for the build host; changing a build
dependency rebuilds and reruns the program. Editor analysis of the build
program's source file uses the same source graph. A build dependency cycle is
a dependency cycle (`GTI-B1603`).

The first version supports plain GTI packages. `GTI-B2006` rejects a build
dependency whose closure contains a build program, `[bindgen]` imports or
package native code, since nothing builds those for the host, and
`[build-dependencies]` on a package whose build script is a `command`.
Registry publication supports registry-only `[build-dependencies]`. Metadata
keeps them in a separate table (Shelf JSON uses `buildDependencies`). Both
tables contribute to the same resolution, cycle checks and locked dependency
graph. The metadata checksum binds each edge's role. Archive verification
compares both tables, including aliases and requirements. The combined limit
is 256 entries. A transitive script approval also records the exact registry
identities of the helper closure compiled into that script. A helper update
requires fresh review. Publishing and fetching do not execute scripts.
Existing direct `allow-build-scripts` entries remain explicit identity grants.

Shelf publication validates the manifest name separately from the publisher
slug. A missing description or license points to the package table. Invalid
values point to their TOML fields.

The output tree is managed below
`build/gti/build-scripts/<package>/<version>/<target>/<profile>/<project-target>`.
The cache identity includes the command or GTI source, host/target/profile,
selected C/C++ compilers, and content of every declared input. GTI-authored
programs additionally include the GTI compiler identity and host C++ compiler.
A matching state is reused only when its structured output still validates;
changed or missing inputs rerun the program. This also applies to the
driver-recorded empty manifest: deleting it reruns the script rather than
assuming its prior outputs were empty. Before execution, prior output and
cache state are removed, so an output-free run cannot reuse old native outputs.
`--jobs N` is forwarded as the
program's parallelism budget and defaults to at most four jobs. `gti check`,
`fetch`, `metadata`, and project resolution never compile or execute build
programs or create their output directories; executable-producing `build`,
`run`, `test`, and `verify` do.

This implementation deliberately does not claim process sandboxing or network
isolation: both GTI-authored and external programs inherit the host environment
except for the documented overrides. Approval therefore means permission to
run arbitrary code from that reviewed, locked package revision. GTI syntax and
ownership checks make the program safer to author; they do not make executing a
third-party build program a sandbox. For correct cache reuse, a program must
derive its outputs only from its declared inputs and the documented context;
ambient environment values and undeclared host files are not part of the cache
identity. Declared input trees must contain only ordinary files and
directories; symbolic links and special files are rejected. Execution is
supported on macOS and Linux; Windows process overrides and package build
programs remain unsupported.

### Vendored Native Dependencies

The repository's optional `packages/` collection exercises this contract with
GLFW, GLAD, SQLite3, cimgui, zlib, libpng, Assimp, libgit2, and CLI11. Its explicit
repository-maintainer preparation command verifies pinned upstream archives and
generates reviewed public GTI units with `gti bindgen`. GLFW, Assimp, and
libgit2 then compile their vendored upstream sources through approved package
build scripts during an ordinary consumer build; no platform archive is checked
into the package. Other native C/C++ inputs compile through isolated package
groups. Libpng, Assimp, and libgit2 compose their zlib dependency through the
normal package graph. Published standalone Git packages carry their vendored
inputs, so their consumers do not run the repository preparation command.
Libgit2 disables HTTPS and SSH transports in its pinned build.
CLI11 remains header-only behind one exception-containing C++ adapter, so it
needs no prepared archive or system library. Its reviewed public declarations
spell the compiler-defined counted-text bridge directly because C bindgen
deliberately rejects the reserved `gti_c_string_view` record.
Generated public bindings are explicit module interfaces. A package facade
exposes a private bindgen dependency only through deliberate exports or
`export import`; an ordinary import does not re-export its declarations. See
[`packages/README.md`](../../packages/README.md) for commands and API limits.

The directly compilable GLAD, SQLite3, cimgui, zlib, libpng, and CLI11 packages
are also published as self-contained repositories under the `gti-lang` Gitea
organization. Consumers pin their complete commit IDs and use the ordinary
locked-Git dependency workflow below. Repository-local path copies remain as
integration fixtures. GLFW, Assimp, and libgit2 manifests select their checked-in
GTI build programs; consumers must explicitly approve their execution. Dependency
acquisition and metadata inspection do not execute those programs.

The composition rules above and the bindgen imports below combine into one
workflow worth naming, because it is what makes a GTI project portable: a
dependency may **vendor a C library** so its consumer needs no separately
installed copy of that library. The native toolchain and any declared platform
dependencies remain prerequisites.

```toml
# In the dependency package.
[package.native]
include-dirs = ["native"]
c-sources = ["native/checksum.c"]

[bindgen.checksum_c]
header = "native/checksum.h"
```

The dependency carries the C source and header in its own tree, generates its
own GTI declarations for them, and exposes the library through ordinary GTI
functions. The consumer declares only the package dependency — path or pinned
git — and, with its lock/acquisition requirements satisfied, `gti build`
generates the dependency's bindings in the managed build tree, compiles the
vendored C into the dependent build as an isolated
native group, and links it. No separately installed checksum library is
searched for or installed on the machine by this workflow.

Two existing rules do the load-bearing work and are worth restating here.
Bindgen aliases are per-package, so a consumer cannot reach
`import checksum_c.bindings;`; it sees only what the dependency chose to
expose in GTI, which keeps the raw C ABI an implementation detail of the
package that vendors it. And a dependency's native group scopes its include
directories and macros to its own declared sources, so a vendored library
cannot leak header search state into the consumer's sources or into the
generated whole-program translation unit.

`project_cli_workflow` covers the whole path end to end over a pinned git
dependency, including the negative case that the consumer cannot reach the
dependency's bindgen alias.

### Locked Git Dependencies

`alias = { git = "<url>", rev = "<full 40-hex commit>" }` declares a pinned
git dependency; branch and tag selectors are rejected so a build plan never
depends on mutable remote state. `gti fetch` is the sole writer of the
workspace `gti.lock` (lock-version 1): it resolves the manifest closure,
acquires every pinned source, and records one sorted entry per git package
with its `name`, `version`, `source = "git+<url>"`, `rev`, a deterministic
`sha256:` checksum of the extracted tree, and its direct dependency names.
Regenerating an unchanged closure is byte-identical, and fetch re-derives
every checksum from the immutable object database, so a locally modified
checkout can never launder content into a fresh lock. `gti fetch --offline`
verifies and extracts from the local store only.

Acquisition never executes repository code. History is fetched into a bare
object database under `build/gti/deps/git/db/` (keyed by URL identity), and
the pinned tree is extracted blob-by-blob with `git ls-tree`/`git cat-file`
into `build/gti/deps/git/checkouts/<url-hash>/<rev>/` — no working-tree
checkout, hook, filter, or submodule machinery runs. Trees containing
symbolic links, gitlinks/submodules, unsafe or `.git` paths, or case-folded
path collisions are rejected. Git discovery follows the toolchain
convention: `GTI_GIT`, then `git`.

`gti build`, `check`, `run`, and `test` consume the lock: every declared git
dependency must be recorded at its exact URL and revision (a missing or
stale lock directs to `gti fetch`), the stored tree's checksum and the
locked package identity are verified before source loading, and mismatches
refuse the build with `GTI-B17xx` diagnostics. A plain build may materialize
a lock-covered missing checkout; `--offline` and `--locked` never run git,
so `gti fetch && gti build --locked` is the reproducible-pipeline shape.
`gti metadata` and `gti clean` never acquire dependencies, and metadata
schema 10 introduced each package's source as `path` or
`git+<url>#<rev>#<checksum>`. A fetched package's own path dependencies must
stay inside its checkout; its git dependencies join the same locked closure
transitively. The workspace model identity carries the git source identity,
so two revisions of one `name@version` never share cache state. Because the
store lives under `build/gti`, `gti clean` removes it; rebuilding then
requires either re-acquisition or a fresh `gti fetch`.

Direct mode also exposes `--emit-native-header`. It runs the same semantic
analysis, optimization compatibility check, and MIR verification as C++
emission, then selects `NativeHeaderBackend` instead of `CppBackend`. The mode
writes one `.h` artifact, defaults to `<entry>.native.h`, applies the loaded
source overwrite guard, and performs no native compilation or linking. It is
mutually exclusive with `--emit-cpp`, `--keep-cpp`, and trailing compiler
arguments. Automatic placement of this generated artifact into project-native
include paths is a later build-system convenience; current projects may check
in or explicitly regenerate the header and list its directory under the
existing native include settings.

Direct mode also exposes `--emit-mir`. It runs the shared semantic analysis,
optimization compatibility check, and MIR verification, then selects
`MirBackend`, which serializes the verified optimized MIR snapshot that
executable backends consume in the deterministic versioned `mir-v*` text
format owned by `MirPrinter`. The mode writes one `.mir` artifact, defaults to
`<entry>.mir`, applies the loaded source overwrite guard, and performs no
native compilation or linking. It is mutually exclusive with `--emit-cpp`,
`--emit-native-header`, `--keep-cpp`, and trailing compiler arguments. The
artifact is an inspection surface for the backend-authority migration; the
serialization contract remains
[`docs/architecture/mir.md`](mir.md).

Project builds expose the same mode: `gti build --emit-mir` resolves the
manifest target, profile, and overrides exactly as an executable build, then
runs the identical `compileToMir` path over the resolved plan and writes
`<target>.mir` beside the profile's executable output under
`build/gti/<profile>/<triple>/`. It performs no native compilation, ignores
the cache, applies the same loaded-source overwrite guard, and is rejected
for `gti check`, `gti run`, and `gti test` and alongside `--keep-cpp`. The
direct and project modes therefore emit byte-identical serializations for
the same resolved configuration.

Direct mode has two further inspection options for the
[RFC 0004 erasure gate](verification.md#rfc-0004-erasure-gate); project builds
do not accept them. `--emit-mir --mir-normalize-loans` serializes the same
verified snapshot after `normalizeLoanBookkeeping`
(`src/compiler/mir_loan_normalization.h`): semantic loan numbers become zero,
EndBorrow instructions are removed and instruction IDs are renumbered densely
per body, so only loan bookkeeping is erased. The flag requires `--emit-mir`.
`--emit-llvm` writes textual LLVM IR, defaulting to `<entry>.ll`: the module
an LLVM executable build at the selected `-O` level hands to target code
generation, after GTI's MIR optimization and LLVM's pipeline, with the
executable build's definition closure and backend options. It is an emission
mode like `--emit-mir`, so it rejects the other emission modes, `--backend`,
`--std`, `--keep-cpp`, debug info, build reports and trailing compiler
arguments. The text carries no temporary path or timestamp and is identical
across runs: the module identifier is the fixed `gti.native.v<abi>`, the
triple is the host's, and only `!gti.source` function provenance names
absolute paths, those of the loaded sources themselves.

For the signature-contract part of that gate, `--emit-mir
--mir-normalize-borrow-dependencies` (which requires `--emit-mir` and applies
after loan normalization) additionally erases borrow-dependency metadata
(`normalizeBorrowDependencies`), and `--emit-borrow-dependencies` writes
`<entry>.borrows.json`: every call or construction whose result carries
borrowed state, with its dependency set in callee terms, and every callee's
contract row, in the `gti-borrow-dependencies-v1` schema documented in
`include/gti/driver/borrow_dependencies.h`. The dump reads the canonical MIR
and identifies bodies and callees by qualified names and semantic type
spellings rather than numeric IDs, and each call by its ordinal among calls of
the same callee in its body. It is an emission mode with the same restrictions
as `--emit-llvm`.

Direct compilation also exposes opt-in optimizer observability without
changing the selected backend:

```text
--dump-mir-before <path>
--dump-mir-after <path>
--optimization-remarks
--optimization-report <path>
```

The reusable `CompilationRequest` carries only capture intent for pre-MIR,
post-MIR, and the structured report. `CompilationResult` owns those optional
values; the CLI owns path validation, atomic publication, human formatting,
and JSON serialization. Output paths must be pairwise distinct and cannot
overwrite any loaded source. When capture is not requested, ordinary driver
callers retain no optimizer dump/report strings and compilation output is
unchanged.


### Shelf registry

Shelf uses an explicit publisher in every package identity. A bare package
continues to use the configured official registry. For private deployment,
connect to the tailnet and choose **Continue with Tailscale** on Shelf. Create
an organization or ask a publisher to grant access. No email verification
or GitHub app is needed for an approved Tailscale account.

```sh
gti login
gti whoami
gti publish --publisher acme --dry-run
gti publish --publisher acme --public
gti logout
```

Compare the device code shown in the terminal with the request in Shelf,
then approve it. Use `gti login --no-browser` to open the link manually on
another trusted device. The CLI stores the device session under the user's
private XDG configuration directory in `gti/shelf-sessions` with file mode
0600 and directory mode 0700. The session is scoped to the HTTPS origin.
Revoke sessions in the dashboard or use `gti logout`.

Use `GTI_SHELF_PUBLISHER` to set a default organization for `gti publish`.
An explicit `--registry official` still selects Gitea. The package name and
version come from the manifest. Shelf previews the tracked file list, byte
count and checksum before asking for confirmation. Shelf publication is public by
default. Use `--private` on every private release. Explicit `--public` remains
supported. Check automated commands using `--yes` before upgrading. Visibility is fixed on first
publication. An existing version cannot be replaced.

Shelf publication (including `--dry-run`) analyzes the archive's modules and
programs through MIR in a temporary tree. It uses the local dependency lock
and cached sources for resolution. Run `gti fetch` first for dependencies.
No build scripts or tests run, and this does not prove linking or execution.
Include required generated imports in the tracked sources. The local lock
is not shipped. The registry separately checks Shelf dependencies against
the audience of the release.

Anonymous Gitea catalogues may require login even for public files. On a
first-page 401 or 403 without credentials, GTI tries concrete versions
declared by the active requirements, retaining normal constraint, metadata
and checksum verification. This can install an available declared version
but cannot discover newer versions. Use a full version or sign in for
short ranges and unversioned discovery. Rejected credentials, file access
errors and partially listed catalogues never take this fallback.

For automation, create a read or publish token in the dashboard, optionally
limited to one package and an expiry date. Pass it via `GTI_SHELF_TOKEN` in
a trusted job and use `--yes` to skip interactive confirmation. Keep tokens
out of project files and command lines. A supplied token takes precedence
over the device session. Public downloads are attempted anonymously.
The private deployment uses `https://gitea.tailbddbd2.ts.net:8443`.
Override with `GTI_SHELF_URL` for another HTTPS installation. Set
`GTI_SHELF_TOKEN_ORIGIN` to the matching origin before using an automation
token on that installation. Use a separate `GTI_PACKAGE_CACHE` for staging.

```sh
gti add acme/http
gti add acme/json@=1.2.3 --as json_parser
gti fetch --locked
gti build --offline
```

The manifest uses a local alias and an explicit source, for example
`http = { registry = "shelf", package = "acme/http", version = "^1.0.0" }`.
Registry metadata, lock entries and cache keys preserve the publisher for
direct and transitive dependencies. The existing one-canonical-name rule
still applies to a resolved workspace. Named Shelf tags are not yet supported.


### Source Package Registries

`gti add libc` queries the logical `official` registry, resolves a complete
metadata graph and acquires verified source archives before editing the project.
It selects the latest complete compatible direct version even when that package
was already transitively locked, then inserts a caret requirement such as
`libc = "^0.1.0"` in `gti.toml`, preserves
unrelated bytes/comments, and publishes the exact closure to the workspace's
`gti.lock`. `gti add libc@=0.1.0` requests an exact requirement. An already
matching declaration can be used to review current locked build-script approvals
in a terminal. Changing an existing declaration's source or requirement requires
an explicit manifest edit. Hyphens in registry names become underscores in default dependency
aliases. The table form allows separate identity and alias:

```toml
[dependencies]
libc = "^0.1.0"
cli = { package = "gti-cli", version = "^0.1", registry = "official" }
```

The generic SemVer implementation is shared by registry inputs, metadata and
resolution. Requirements support caret (including bare versions), tilde,
`=major.minor.patch`, and `*`; missing minor/patch parts are zero-filled in
ranges. Caret respects the first nonzero component, so `^0.2.1` excludes
`0.3.0` and `^0.0.3` excludes `0.0.4`. Prereleases require explicit opt-in at
the same major/minor/patch. Build metadata has no precedence. Version core
components are bounded to unsigned 64-bit values; unsupported requirement
operators fail rather than acquiring different semantics in a backend.

A registry requirement can also be a case-sensitive package tag, for example
`glazier = "latest-beta"` or `tools = { package = "demo", version = "helloworld" }`.
A tag starts with an ASCII letter and contains up to 64 ASCII letters, digits,
dots, underscores or hyphens. All names, including `latest`, are publisher-defined.
Use `gti publish --tag latest --tag known-good` to assign tags in order after
publication completes. Dry runs validate names without contacting a registry.
Use `gti tag add demo@1.2.3 known-good` to move a tag to a published version,
and `gti tag list demo` to see assignments. Both accept `--registry <name>`.
Each move is independent. A failed move leaves the immutable publication and
earlier successful moves intact. Retry the missing assignments with `tag add`.

Online unlocked `gti fetch` resolves each encountered tag once per registry
and package, including transitive requirements. The tag denotes one exact
version, including any prerelease and build metadata. Other constraints must
also accept it. A move may intentionally select an older version. Lock v2 stores
the sorted `tags` array on tagged entries alongside the exact version and hashes.
Locked or offline use requires the requested tag in the lock and never consults
live tag mappings. `gti fetch <alias>` targets a direct registry dependency
of the current package, preferring its newest compatible version or following
its tag. Other tags keep their locked targets where present. Resolution still
checks the whole workspace and may update required dependencies.

`gti fetch` never edits dependency declarations. After resolving tags it first attempts the complete
compatible locked solution, without version-list requests, then backtracks
through descending candidates only if the declarations make that solution
unusable. Sources are downloaded only after metadata resolution succeeds.
`gti fetch --locked` may populate missing exact sources but refuses any lock
change. `--offline` requires cached metadata/archives and may unpack them locally.
Normal registry builds,
checks, metadata and LSP facts require a compatible lock and already cached
complete extracted sources; they neither perform registry HTTP requests nor
create cache files/directories. Existing Git acquisition
policy is unchanged. Registry versions are unified per logical registry/package;
the existing unique canonical package-name and acyclic workspace rules remain
authoritative. Published registry packages currently require registry-only
dependencies; root projects may mix registry, path and pinned-Git sources.

The default logical mapping is owned by one configuration layer:
`official -> gitea-generic -> https://git.internal.howetotech.dev -> gti-lang`.
Override it in `$XDG_CONFIG_HOME/gti/registries.toml` (falling back to
`$HOME/.config/gti/registries.toml`) or a file selected by `GTI_REGISTRY_CONFIG`:

```toml
[registries.official]
backend = "gitea-generic"
url = "https://git.internal.howetotech.dev"
owner = "gti-lang"
token-env = "GTI_REGISTRY_TOKEN"
```

On macOS, authenticate once using `gti registry login` (default `official`) or
`gti registry login <name>`. Normal login prompts for your Gitea username,
hidden password, and an optional hidden six-digit authenticator code (leave it
empty when 2FA is disabled). GTI explicitly creates one named token through
Gitea's token API using Basic authentication, requests only `read:package`,
verifies package-read access to the configured owner, and saves only the token
in macOS Keychain. Passwords and authenticator codes are ephemeral inputs:
never stored in Keychain, config, manifests, caches or reports, and never
accepted in command-line arguments. Subsequent `add` and `fetch` commands use
the saved token automatically. `gti registry login --publish` requests
`write:package` instead; it implies read but does not grant any repository,
user-profile or administrative scope. Gitea's package scope covers the account's
package access, not one owner; the local credential lookup is owner-scoped.

Use `login --token` for hidden entry of an existing personal access token,
including accounts whose SSO/WebAuthn/server policy disallows password-based
API authentication. Token validation and replacement retain the same behavior.
OAuth/browser/device login and refresh are not implemented. Gitea's password
and TOTP authentication policy remains server-owned; the optional 2FA prompt
avoids inferring a challenge from version-specific error messages.

Token names contain a scope fingerprint and a unique 128-bit attempt nonce.
GTI never lists or deletes preexisting account tokens. A failed validation/save
or malformed/uncertain issuance triggers best-effort revocation of only the
attempt's generated token name; confirmed creation is not retried automatically.
If cleanup cannot be confirmed, `GTI-B1727` directs manual removal in the account's
access-token settings. An interruption or lost response can still leave that
named token remotely; a server that consumes TOTP codes may reject cleanup using
the already used code. A failed saved-credential replacement preserves the
previous local login. Repeated successful password logins create new server
tokens; GTI does not silently revoke previous logins on other devices.

`gti registry status [name]` reports the selected credential source without
showing the token or contacting the server. `gti registry logout [name]` removes
only that scoped Keychain record, idempotently; it does not revoke the server's
token. `login --token-stdin` retains its meaning: one preexisting token from a pipeline,
with an optional final LF/CRLF. Avoid commands that expose the token in shell
history or process arguments; use a secret manager's output instead.
Nonterminal login without that option fails rather than reading a secret with
echo enabled. Terminal cancellation restores echo.

An explicitly set `token-env` variable takes precedence over Keychain, for CI
and existing automation. An explicitly empty variable selects anonymous access
and disables Keychain lookup; unset it to use saved login. Login always validates
the newly entered token, ignoring existing stored/environment values, and only
replaces the saved record after validation succeeds. Logout leaves environment
overrides alone and reports that they remain set.

`RegistryCredentialStore` is a backend-neutral protected-storage interface;
`Registry::authentication()` and `validateCredential()` are optional transport
capabilities. Optional `issueCredential()`/`discardIssuedCredential()` let a
backend implement password-to-token exchange and rollback through GTI-owned
ephemeral input and opaque attempt identity, independent of metadata/archive
formats. The shared driver owns validation-before-save and rollback; the CLI
owns prompts and permission intent; Gitea alone owns Basic/OTP headers, token
paths/JSON and scope spellings. Credentials are typed
access tokens in a versioned private record, scoped by the logical registry,
normalized configured endpoint (trailing slashes removed) and owner/realm. The
Keychain service is `dev.gti.registry.credentials.v1`; its account is the full
SHA-256 of a length-framed scope tuple. Changing endpoint or owner deliberately
requires a new login. Package-format/backend changes alone do not alter scope.
No enumeration of unrelated Keychain items or plaintext fallback is performed.
Keychain access errors fail visibly, with an environment-variable alternative;
GTI requests noninteractive OS access. Unlocking/access authorization, stable
code signing and reauthorization after replacing a locally built executable
remain OS concerns. The private Objective-C++ adapter links system frameworks,
not an external secret-storage library. Other hosts currently support environment
tokens and anonymous access only; protected-store adapters and new credential
kinds can be added without changing the resolver or package formats.

Credentials belong only in the OS store or the named environment variable,
not the project, lock, archive, metadata, reports or package cache. Store lookup
is lazy and cached for one acquisition/publication provider lifetime; ordinary
offline builds, checks, metadata and LSP facts never request credentials, nor
does `publish --dry-run`. Anonymous public reads are supported when permitted
by the server; a server that requires sign-in also needs a package-read token
for `add`/`fetch`. The current official server requires authenticated discovery.
Use `gti registry login` on macOS, or set `GTI_REGISTRY_TOKEN` outside the project
for its default mapping.
Publication requires a package-write token. HTTPS uses the existing dynamically loaded
libcurl host transport with certificate verification; redirects are never
followed and response bodies are not included in failures. Plain HTTP is
admitted only on explicit localhost/127.0.0.1 ports for local development tests.
Unsupported registry names/backends/configuration fail closed.
Non-default registry definitions require explicit backend, URL and owner;
their default credential variable is `GTI_REGISTRY_<UPPERCASE_NAME>_TOKEN`
(hyphens become underscores), never the official registry's token. An explicit
`token-env` may override that user-owned credential scope.

Gitea adaptation alone owns its REST paths, response schema and pagination.
`Registry`/`RegistryProvider` expose version enumeration, metadata, archive bytes
and publication; the resolver has no Gitea URL construction. For tags, the adapter reserves the non-SemVer version `gti-tags` on each package.
Its immutable files are named with the lowercase hex of the tag bytes, a dot
and an increasing decimal generation. Each contains the exact target version.
The highest generation wins. A concurrent claim of the same file fails without
overwriting another writer. Tag listings are bounded to 256 current names,
10,000 generations per tag and a 16 MiB file index. Ordinary SemVer discovery
ignores this version. Each published source version has
`source.gtipkg` and a normalized `package.toml` (`registry-version = 1`, canonical
manifest name/version, public registry name, dependencies and archive SHA-256).
`package.toml` is uploaded last and acts as the completeness marker. A version
without it is not a GTI publication. Existing/partial versions are never resumed
or overwritten; publication preflights files, then the no-overwrite archive PUT
claims the version before final metadata is uploaded. Concurrent losers stop
before publishing metadata. Administrator deletion/replacement is outside this
immutability contract and cannot be made safe by client-side checksums alone.
See [Gitea's Generic Package API](https://docs.gitea.com/usage/packages/generic/).

Package manifests may declare publication metadata:

```toml
[package]
name = "example"
version = "1.0.0"
description = "A short explanation of what the package does"
license = "MIT OR Apache-2.0"
license-file = "LICENSE" # Optional with license; required instead for custom terms.
```

These three fields are optional strings for local builds, checks, tests and
metadata queries. `gti publish` (including `--dry-run`) requires a non-blank
`description` and at least one of `license` or `license-file`, before any
credential access or upload. A supplied `license` must be a valid SPDX
expression: identifiers and exceptions from the pinned SPDX License List
3.29.0 (including deprecated identifiers), `AND`, `OR`, `WITH`, parentheses,
and the adjacent `+` suffix are supported. Identifiers are case-insensitive;
operators are uppercase. Expressions are limited to 4,096 bytes and 32 nested
parentheses. Validation is offline; `scripts/generate_spdx_ids.py` regenerates
the identifier catalog from that release's two JSON index files.

Custom terms may use `license-file` alone, or a `LicenseRef-<id>` expression
with `license-file` containing those terms. External `DocumentRef` references
are unsupported because the package does not supply an SPDX document mapping.
When both fields are present both are validated. `license-file` is an exact,
package-relative portable archive path, with `/` separators and no `.` or `..`
components. It must name a non-blank Git-tracked regular file included in the
archive; directories, symlinks and files outside the package are rejected.
GTI validates the declaration and presence, not legal compatibility or whether
the text accurately describes the author's licensing intent.

Normalized registry metadata preserves these fields and archive validation
requires them to match the packaged manifest. Older publications without these
fields remain consumable; new fields require an updated GTI client.
`gti metadata` exposes nullable `description`, `license`, and `licenseFile` on
the selected package and workspace package entries. This does not extend
`std.package` or the build-script context beyond their existing name/version.

`gti publish` inventories Git-tracked regular files without running repository
code. The archive contains current working-tree bytes, not machine-local build
outputs, with executable bits from the Git index. Symlinks, submodules, merge
conflicts, credential-bearing `.env` paths, managed build/toolchain directories,
lockfiles, traversal and portable path collisions are rejected. Its manifest
is validated after relocation before any upload. `--name libc` separates the
public registry name from a canonical manifest name such as `gti-libc`.
`--dry-run` reports file count, size and checksum without reading credentials,
uploading, executing native hooks, compiling or retaining a cache entry.

#### Local source packages and archive format

Run `gti package` in a Git-tracked project to produce
`build/<name>-<version>.gtipkg`. Choose another destination with
`gti package --output PATH`. Use a fresh output path. The CLI uses the
publication inventory and validates the relocated package. The following
commands work offline without credentials, uploads or package execution.

```sh
gti package --output example.gtipkg
gti package inspect example.gtipkg
gti package verify example.gtipkg
```

Inspection lists files, format, size and checksum. Verification also checks
the package manifest and its references after relocation. Neither command
authenticates the publisher. Use the locked archive checksum for identity.
GTI programs can import `std.package.archive` to read and write binary
archives in memory. The module validates the container. Package semantics
and registry publication policy belong to the driver.

New packages use **GTIPKG2**. All integers are unsigned and little-endian.
The header is eight ASCII bytes `GTIPKG2\n` (last byte LF), a u32 file
count, a u64 index byte length and a u64 payload byte length. The index
immediately follows the header, then the payload. No padding or trailing
bytes are allowed. Each index record contains, in order,

| Field | Encoding |
| --- | --- |
| Path length | u32 |
| Offset from start of payload | u64 |
| Stored length | u64 |
| Original length | u64 |
| Flags | u8, bit 0 executable, bit 1 LZ4, all other bits zero |
| SHA-256 of original file bytes | 32 binary bytes |
| Relative path | Exactly the declared length, portable ASCII, no terminator |

Paths are strictly increasing in byte order. Payloads are contiguous in
index order starting at offset zero. A raw file has equal lengths. A
compressed file occupies one independent [raw LZ4 block](https://github.com/lz4/lz4/blob/dev/doc/lz4_Block_format.md) with no frame or
dictionary and must be strictly smaller than its original. Writers choose
compression per file. Readers check the full layout and expansion budget,
then decode and verify each digest. The non-executable root `gti.toml`
holds the authored manifest. Keeping the separately downloadable normalized
`package.toml` outside the archive permits metadata-only dependency solving
and avoids embedding a checksum of the archive inside itself.

Readers also accept **GTIPKG1** with its original bytes and checksums.
After `GTIPKG1\n` and a u32 count, each record contains a u32 path length,
u64 file length, u8 executable flag (0 or 1), path and uncompressed content.
Older clients require an upgrade before consuming v2. Do not repack
published v1 releases or regenerate existing locks for this transition.

Both formats accept 1–10,000 regular files, at most 4,096 bytes per path
and 64 MiB per file. Encoded bytes and expanded v1-equivalent size
(12 bytes plus 13 bytes per file, paths and uncompressed data) are each
limited to 256 MiB. No links, devices, timestamps or owner records are
encoded.
Registry limits remain 256 resolved packages, 1,024 metadata queries,
32 MiB of metadata and 8,192 solver attempts.

Registry closures use lock-version 2; pure Git closures retain byte-compatible
v1 serialization and both are readable. Registry entries carry logical registry,
public and canonical package names, exact version, archive and metadata SHA-256,
and exact logical dependency edges. Physical Gitea URLs are not package identity.
Archive manifests must match metadata identity and dependency declarations.

The user cache is outside the source tree: `$GTI_PACKAGE_CACHE`, otherwise
`$XDG_CACHE_HOME/gti/packages`, `$HOME/.cache/gti/packages`, or
`$LOCALAPPDATA/gti/packages`. Managed keys hash logical registry/package, version
and archive digest. Metadata, archive bytes and every extracted file are checked
before source loading, including extra files and executable modes on POSIX.
Cache descendants cannot be symlink redirects. Immutable cache files publish
atomically with a no-replace hard link; cache filesystems must support hard links.
Complete source directories publish by rename, and concurrent fetches verify
the winning directory. Changed cached/server content is an integrity error,
left untouched for investigation—not silently replaced or relocked. Removing
only a known affected cache entry and fetching again does not authorize registry
mutation: the old lock checksum still applies.

Native inputs and consumer-approved build programs use the ordinary package
graph and existing approval policy; acquisition executes neither. Direct
`gti source.gti` behavior and frontend/language semantics are unchanged.
Manifest editing uses a source overlay to resolve proposed declarations without
writing them. Both output files are staged before atomic per-file renames; a
failed lock publication restores the original manifest where possible. A crash
between renames can leave a detectable stale lock, not a half-written file.
No cross-file crash-atomic transaction or hostile-local-writer sandbox is claimed.
Name ownership relies on Gitea's `gti-lang` publishing permissions; signatures,
yanking, search, mirrors, multiple versions of one canonical package and general
feature/target solving remain outside this bootstrap.

Driver diagnostics `GTI-B1710`–`GTI-B1723` distinguish invalid requirements,
missing packages, transport/authentication, malformed metadata, missing archives,
resolution conflicts, integrity, unsafe archives, duplicate publication,
configuration, resource limits, storage and conflicting manifest edits.
Existing `GTI-B1701`/`GTI-B1703` retain stale/missing-lock and offline meanings.

### Read-Only Project Facts

`gti/driver/project_facts.h` publishes the resolved project as a read-only
value for consumers that must agree with `gti build` and `gti check` about
what a project means without building, fetching, or mutating project state.
`resolveProjectFacts` answers for the project containing a directory;
`projectFactsFromWorkspace` describes a workspace a caller already resolved.

The published facts are the workspace root and whether a `[workspace]` table
declared it, the resolved package closure with each package's identity,
membership, manifest/package/source roots, selectability, git provenance, and
direct alias edges, the package source-root graph, the selected package's
declared profiles and targets with their own configuration flags, package-level
configuration flags, the profile
a command selects when none is named, and the workspace-graph model identity.
`analysisConfiguration` assembles a declared profile and optional named target
using the same flag composition as the build path. An unknown profile or named
target returns no configuration; omission of a target includes package/profile
flags only. `targetForSource` infers a unique matching entry root or the only
target in a single-target package; ambiguous roots and shared files in a
multi-target package have no inferred target. Profiles also publish their warning groups and
dependency-warning setting; `packageWarnings` resolves the same consumer-owned
package policy used by build plans. Native settings, output layout, and cache
policy are build concerns and are deliberately absent.

Resolution runs no native tool, no git process, and no build, and creates no
directories. It uses the same dependency policy as `gti metadata`: a stored
checkout is still checksum-verified and `gti.lock` remains the coverage
authority, so an unmaterialized or unlocked git dependency is reported as a
diagnostic rather than acquired.

`gti_lsp` consumes these facts before analysis and completion. It passes the
published analysis configuration and package source-root graph to the same
frontend APIs as project compilation, while canonical-path open-document
overlays remain authoritative over disk. A project-resolution failure is
published as the driver's structured diagnostic; a discovery miss retains
standalone-file behavior. Watching `gti.toml` and `gti.lock` invalidates all
open project snapshots without allowing the editor to fetch or build.

The package source-root graph is the fact that makes this a shared answer
rather than a convenience. It cannot be reconstructed from one manifest, so a
consumer that reads `gti.toml` itself resolves no package includes at all
while the build path resolves them, and the two silently disagree. A build
plan's model identity extends the workspace-graph identity these facts publish
with its configuration flags and bindgen imports.

`projectIncludeSearchRoots` derives editor include-discovery authority from
these same facts: the selected package root (excluding nested other packages)
and each direct dependency's source root with its declared alias. The compiler
then discovers and validates declarations; the driver does not interpret GTI
names. Project-resolution errors never authorize a partial dependency search.
The direct compilation driver retains standard-library include advice by
calling the same compiler suggestion service after its loaded-input frontend;
it does not need a second header catalog or a project scan on successful builds.

### Installing Programs

`gti install [target]` builds one executable target exactly as `gti build`
would and copies the result into `<root>/bin`, so it can be run by name.
`gti uninstall <name>...` removes programs it installed, and
`gti install --list` prints them. This first phase supports macOS and Linux;
on Windows both commands exit with a usage error.

```text
$ gti install
  Building  tea (release, arm64-apple-macos)
       ...
  Finished  tea (4.10s)
Installed tea [release, arm64-apple-macos] -> /Users/me/.local/bin/tea
$ gti uninstall tea
Removed tea -> /Users/me/.local/bin/tea
```

- **Source.** The project is resolved from the current directory, or from
  `--path <dir>`. Target selection, `--package`, dependency policy, and every
  build override match `gti build`. Test and library targets are refused, as
  is a `--target` triple other than the host, because the program is placed on
  this machine.
- **Profile.** `release` unless `--profile`/`--release` selects one.
- **Root.** `--root <dir>`, then `GTI_INSTALL_ROOT`, then `$HOME/.local`. The
  default matches the README's toolchain install prefix, so the programs land
  beside `gti` in a directory that is normally already on `PATH`. A relative
  `--root` resolves against the current directory; a relative
  `GTI_INSTALL_ROOT` and the filesystem root are refused. When `<root>/bin` is
  not on `PATH`, install prints a note on stderr.
- **Ownership record.** `<root>/share/gti/installs.toml` records each
  installed program's file name, package, version, target, profile, and
  source package root. It is the ownership boundary, because the default root
  is shared with other tools. Install replaces a program only when the record
  names the same package. A file the record does not name, or one recorded for
  another package, is refused (exit 64) before building, and left untouched,
  unless `--force` is given. Uninstall removes only recorded names. A record
  that cannot be read, or that names a program with a path separator or
  traversal, fails closed (exit 74); it is never treated as empty or obeyed.
- **Publication.** The executable is copied to a staged sibling, made
  `0755`, and renamed over the destination. A running copy of the previous
  program keeps its file, and no reader sees a partial one. The record is
  rewritten through the same stage-and-rename step, before the program is
  published: a record without its file is harmless, while an unrecorded file
  would block the next install. A failed publication tries to restore the
  previous record. An exclusive `flock` on `<root>/share/gti/installs.lock` serializes
  record updates between concurrent `gti` processes.
- **Removal.** Uninstall attempts every name it is given and returns the first
  failure's status: 64 for a name that is not recorded, 74 for a filesystem
  failure. A recorded program whose file is already gone only loses its
  record, with a warning. One whose file is no longer a regular file was
  changed by something else and is left alone, record included.

The driver owns root resolution, the record, and publication
(`gti/driver/install.h`); the CLI owns arguments, the build, and messages.
Installed programs are copies, so `gti clean` does not affect them. Building
still uses the project's own `build/gti` directory and cache.

## Whole-Program Project Cache

`gti build`, `gti run`, and `gti test` use a workspace-local,
content-addressed whole-program cache by default. Declared native C and C++
sources, declared native include directories, declared native library search
directories, content-complete exact link files (regular non-thin archives,
relocatable objects, and universal files made only of those), and `-l` names that resolve to exactly one
content-complete file inside a declared search directory participate in cache
identity exactly and no longer force a bypass. On Apple hosts, named frameworks
also participate when a bounded probe through the selected compiler, target,
and SDK policy produces a linker map naming one exact framework text stub or
binary; that selected file joins by canonical path and content. The same probe
answers a `-l` name that no declared directory holds, such as `icucore`, when
the linker selects a text stub from the SDK. A dependency
package's composed native group participates on the same terms as the selected
package's own native inputs. The remaining conservative bypasses are opaque
native argument vectors, frameworks for which an exact Apple linker trace is
unavailable, `-l` names that do not resolve inside the declared search
directories or resolve ambiguously within one, link inputs
that are not content-complete (thin archives, linker scripts, shared
libraries, and unrecognized formats), dependency-injecting native environment
search paths, and any input whose exact identity cannot be established. Direct
`gti source.gti` mode and `gti check` remain uncached. `--no-cache` disables
both lookup and publication for one project build/run/test command; under
`--verbose`, the CLI reports the cache identity and whether the request hit,
missed, recovered a corrupt entry, or was conservatively bypassed with its
reason.

The cache does not parse includes or manifests independently. The driver calls
`loadCompilationInputs`, which uses the compiler's existing `SourceLoader` to
produce the exact `SourceGraph`, source text, source diagnostics, and logical
dependency edges for the request. A miss moves that same loaded state into
`Frontend::analyzeLoaded`; a hit occurs before parsing, semantic analysis, HIR,
MIR, backend generation, or final native linking.

The current key includes:

- the GTI release and project-manifest model identities, normalized GTI
  configuration flags, backend C++ standard, optimization, execution profile,
  target triple, and complete GTI data layout;
- the source-level debug policy and, when it is on, every loaded unit's path
  as loaded plus (on Darwin) the `dsymutil` command, executable content and
  version, because debug artifacts embed those paths and the bundle is that
  tool's output;
- for an internally enabled dormant library plan, its library/shared kind and
  canonical public-symbol-to-qualified-function export rows (ordinary
  executable/test identities remain byte-compatible);
- the ordered `SourceGraph::preludeRoots()` logical identities, followed by
  SHA-256 content identities for every loaded GTI unit, ordered logical source
  edges, and standard-library import names;
- embedded file inputs by requesting unit and call offset, with the exact
  loaded bytes hashed by SHA-256. Changing only an asset invalidates the cache,
  and a missing asset cannot reuse the last successful executable;
- the files procedural macros read through `std.macro` (RFC 0018) in this
  target's previous build, each as its package root, package-relative path and
  current state, either the SHA-256 of the observed bytes or an explicit
  absence for the case-exact path.
  Such files are not known before semantic analysis, so after each successful
  compile the driver records the set the build observed in
  `macro-inputs-v2/<output identity>` under the cache root. A build whose
  observed set differs from the one its keys covered publishes nothing under
  those keys (the whole-program entry, the compiled-object entry and the
  verified-unit queries) and records the new set; the next build is keyed by
  it. For a standalone object followed by a native relink the driver can
  immediately publish under a corrected key. It retains the original source
  and policy fingerprint and appends the successful compilation's actual
  observations, including absent paths. Whole-program and verified-unit
  entries still wait for a build whose observations match its initial keys.
  Targets whose
  macros read nothing add nothing to the key. The checked-library cache sees
  the same reads through `BuildInputs`, and an expansion that read files is
  never stored in the cross-run expansion cache;
- the native C++ compiler command, resolved executable content, and `--version`
  output (plus the same identity for the C compiler when C sources are
  declared);
- the runtime archive and include tree. For a plain LLVM build with no user
  native inputs, the tree identity omits only the installed `gti-llvm` SDK
  subtree: generated LLVM objects and their final link do not read those
  headers. Other top-level entries, including `gti` runtime headers, retain
  content identity. Any user native input or non-LLVM build retains the full
  include tree, so native include lookup and header-only groups still
  invalidate conservatively;
- selected native standards;
- declared native include directories as full sorted tree identities, so
  adding, removing, or editing any file below a declared include root changes
  the key and header shadowing cannot restore a stale executable;
- declared native library search directories as the same full sorted tree
  identities, so any file appearing, changing, or disappearing below a
  declared `-L` root changes the key and a dropped file cannot shadow an
  implicitly resolved library behind a stale entry;
- for every `-l<name>` operand, the concrete file it resolves to: the driver
  searches the declared library directories in the exact order the link
  command emits them, and joins the resolved file's path and content identity;
- for every composed dependency native group, in composed order: the
  contributing package identity, its include and library search directories as
  full tree identities, its validated exact `-D`/`-U` macro spellings, its
  selected C standard, its declared C/C++ sources with the same native
  dependency discovery probe applied under the group's own include scope and
  macros, and its ordered link operands under the same content-complete and
  name-resolution rules;
- for every declared C or C++ source, a native dependency discovery probe: the
  driver runs the exact object-compile argument vector with `-E -MD -MF`,
  consumes the compiler's own make-style dependency report for the exact
  discovered input set, hashes every discovered file's content and path
  identity, and hashes the preprocessed translation unit itself so include
  resolution is captured as the compiler saw it at lookup time (memoized as
  described below, so an unchanged source does not rerun the preprocessor);
- exact link files and file link operands classified content-complete by
  magic (regular archives and relocatable objects), with content identity; and
- bounded scalar native-toolchain environment values that affect policy without
  injecting a mutable search root.

The deterministic preprocessing policy is part of discovery: a declared source
or discovered dependency spelling `__DATE__`, `__TIME__`, or `__TIMESTAMP__`
bypasses the cache, because object content would depend on ambient build time
that no input content identity can record. The scan is a conservative byte
match; a spelling inside a comment costs a rebuild, never a stale hit. A
failed probe, unreadable discovered input, or unparseable dependency report
likewise bypasses with an `identity unavailable` reason.

Discovery is memoized beneath `build/gti/cache/native-discovery/`, one
`gti-native-discovery-v2` record per probe, keyed on the native environment
values, the compilers' command, executable content and version, and the exact
probe argument vector with its staged output paths blanked. A record holds the
preprocessed unit's digest, every discovered file with its content digest and
a file stamp (device, inode, size, modification time and change time),
and the entry-name digest of
every directory where a new file could change include resolution: the parent
of every discovered file (quote lookup) and every declared and toolchain
include directory (angle lookup). During one build, a header hash or directory
listing can be reused across native sources when the filesystem still
reports the same settled identity. At lookup the driver checks those
directories and checks every dependency: an unchanged stamp that settled at
least two seconds before the record was written vouches for its digest,
anything else is rehashed and must match. A record that holds contributes
exactly the identity bytes the probe would have and the preprocessor is not
run; otherwise the probe runs and rewrites the record. Writing a record is
best effort; a missing or unparseable one only costs a probe. The residual
difference from re-running the preprocessor is a new file in a system include
directory that contributed nothing before and now shadows another system
header; toolchain changes of that kind are the compiler identity's domain.

Application GTI paths in a resolved package graph use package
`name@version` plus the package-relative unit path; standalone application
paths remain relative to the selected source root. Standard-library units use
logical import names, and toolchain resources use content identity. A pure-GTI
workspace can therefore move together with its `build/gti` subtree without
invalidating an otherwise identical entry. Explicit external/native paths
retain canonical path identity because native `__FILE__`, search order, and
external ownership make those paths semantically observable.

Prelude-root order is execution-semantic input, so it is hashed before the
otherwise canonicalized unit/dependency facts; reordering roots changes the
cache key even when their contents and edge set are identical. Current direct
and project executable requests resolve one canonical standard-library prelude.
Test-suite requests additionally select the owned-argument units needed by the
dispatcher. Secondary prelude roots have distinct configuration-order logical
identities. There is no user free-form override.

Schema-v4 entries live beneath `build/gti/cache/v4/<sha256>/` and begin with the
`gti-build-cache-v4` metadata marker. Older entries and metadata are not
interpreted under this schema. Each v4 entry contains generated C++, the
executable, for a Darwin debug build a `symbols.dSYM` copy of the published
bundle, and strict
metadata recording the digest and size of the first two and a digest over the
bundle's files (or `symbols none`), followed by the digested sorted test catalog.
Executable permissions are recorded as well. Metadata is published last and
acts as the commit marker. A hit verifies every digest and the executable mode
before atomically copying the executable to the requested output; it
also restores generated C++ when `keep-cpp` is active. Missing entries rebuild
normally. Incomplete or corrupt entries are diagnosed, never executed, and
are replaced only after a successful rebuild. Cache-publication failure does
not discard a successfully published program. Deleting only `build/gti/cache`
does not modify sources or published target artifacts; `gti clean` deliberately
removes the entire validated `build/gti` subtree, including both.

Native-object storage uses schema v6 under `build/gti/cache/v6/<sha256>/`.
Metadata stores the object count and ordered digests. `artifact.o` is the first
object and `artifact-1.o`, `artifact-2.o`, and so on hold subsequent objects.
Lookup checks the digest and regular-file status of every object, along with the
executable, permissions and test catalog, before restoring the build. The
backend artifact retains the ordered object list on a cache hit. Embedding
libraries retain their separate one-object schema.

LLVM reuse additionally consumes a producer-owned query of the same target
machine factory used for object emission: resolved triple, data layout, CPU,
features, relocation/code model, code-generation optimization and private
execution ABI revision. The key includes the backend identity schema and LLVM
version plus the exact containing compiler executable's content; the build
requires the LLVM backend closure to be statically linked, so those bytes also
identify the actual LLVM implementation, including dirty builds. Existing
source/dependency, runtime-content, native-toolchain and debug/policy inputs
remain part of the key. An unavailable required identity bypasses; no CPU,
feature, relocation or ABI fact is guessed. LLVM debug requests use the composed
O-LLVM-15 source/parameter and instruction/terminator metadata hooks; ordinary
local lexical scopes, receiver/pack bindings and optimized inline availability
remain dependent on their owning verified producer facts. The driver does not
infer those facts from the AST or emitted representation.

Object identity schema `gti-llvm-object-identity-v2` additionally records the
actual debug boolean and stable diagnostic instrumentation spelling. The
LLVM-free API exposes None, Address, UndefinedMemory,
AddressAndUndefinedMemory and Thread; UndefinedMemory denotes only original
generated load/store null/alignment checks, not complete UBSan. Immutable driver
requests select these policies through `withLlvmInstrumentation`, after explicit
LLVM backend selection. Object generation and cache identity use one options
mapping. Address, UndefinedMemory and their combination use the generated LLVM
pipeline and matching native runtime plan; unknown values and C++ combinations
reject. Thread remains gated on communicating-runtime provenance.
The default None policy retains current execution. Binary cache payload v5 is unchanged.

For a non-None request the driver resolves matching upstream Clang and compiler-rt
before source loading, cache restoration or publication. It records the selected
compiler and implementation files, reported flat default configuration, resource
and runtime roots, exact runtime files, native link plan and SDK library/settings
identity. On Linux the actual Clang link plan determines one installed runtime
directory beneath its resource library root; distributions may report a missing
per-target directory while selecting an installed alternate layout. Multiple
runtime roots or links escaping the resource tree reject rather than guessing.
It replays that identified configuration explicitly; a different Clang
version, opaque configuration/dependency graph, or unavailable runtime rejects.
Native preprocessing, C/C++ object compilation and final linking consume the same
resolved arguments. Bounded UndefinedMemory compiles native providers with only
null/alignment checks; `-fsanitize=undefined` selects its link runtime. None adds no
runtime query or dependency. Thread still needs verified communicating-runtime
provenance, and instrumented report replay/external native-link provenance remain
prerequisites. The isolated compatibility probe is C ABI source, never generated C++ for a GTI
body. Native runtime link/start controls do not establish generated GTI
instrumentation acceptance. The generated-memory probe separately exercises O0
and O3 valid access/cleanup, native-runtime identity, cache separation/restoration,
failed publication and invalid loads executed by GTI-generated instructions.
It does not claim complete UBSan, foreign-library or Thread coverage.
The explicit `llvm_native_runtime_identity` fixture, `shared_ownership_instrumented`
and `compact_owner_layout_instrumented` are registered only with
`GTI_LLVM_RUNTIME_TEST_COMPILER` set to a matching Clang++; they fail on a
mismatch rather than counting a missing runtime pair as passing coverage.
"Matching" means the upstream Clang of exactly the LLVM version the tree links:
Apple clang is rejected, and so is a Homebrew Clang of another point release
(set it to the Clang beside the configured `LLVM_DIR`, not the newest
installed LLVM). On Linux the reviewed toolchain's `clang++-<major>` and
`llvm-<major>-dev` come from the same apt.llvm.org repository and pair; the
daily sanitizer run (`sanitizers.yml`, job `runtime-identity`) runs all three
against that system LLVM. Release builds bundle LLVM without a Clang binary or
compiler-rt, so the full-validation integration shards do not register them.

When only a native input changed, the build compiles the native sources and
links them with the GTI objects of the earlier entry, whose GTI inputs were the
same. A small `object-entry-v1` row names that entry. Programs with warnings
are compiled again so that the warnings are shown.

Three narrowings hold by an exact-identity argument, stated here because each
one moved an input out of the bypass list.

- A declared native library search directory is exact for the same reason a
  declared include directory is: its full sorted tree identity records every
  file below it, so any file that could answer a name — the project's own or
  one the toolchain resolves implicitly — is part of the key before the linker
  ever sees it.
- A `-l<name>` operand is exact when the driver searches the declared
  directories in the order the link command emits them and finds exactly one
  modeled candidate: a declared `-L` directory precedes every implicit
  toolchain directory on the command line, so the first declared directory
  holding a candidate is the directory the linker selects from, and that
  file's own content identity then joins the key. Resolution deliberately
  refuses more than it accepts. A directory holding two modeled candidates, or
  any `lib<name>.*` spelling outside the modeled set, is ambiguous rather than
  guessed; a name with no candidate in any declared directory resolves through
  implicit system directories, so it bypasses unless Apple's linker map names a
  text stub for it. That answer is kept while the compiler, the SDK and every
  directory the linker reports searching are unchanged; a `-l:file` exact-name
  selection or a path-bearing spelling means different things to different
  linkers and is never resolved; a search directory that cannot be enumerated
  bypasses rather than being reported as empty. A resolved file still passes
  the content-complete classification, so a name answering with a shared
  library or stub bypasses exactly as an explicit one does.
- A dependency native group is exact because composition already restricts it
  to inputs the driver can identify: package resolution rejects a dependency's
  linker and raw argument vectors outright and admits only exact `-D`/`-U`
  macro spellings, so a group carries declared sources, its own include and
  library directories, and ordered link operands — every one of which reaches
  the same discovery probe, tree identity, and link-input classification the
  selected package's inputs reach. The probe repeats the group's own include
  scope and macros, which is exactly what its object compile uses.

The remaining bypasses are exact-identity boundaries, not native-source
boundaries. Opaque `c-compile-args`, `compile-args`, `link-args`, and
`raw-args` bypass because options such as `-include` and linker scripts can
introduce undeclared inputs outside the probed translation units and the final
generated-C++ link. A named framework is cacheable on Apple only after GTI
links a temporary empty program with the selected compiler and target policy,
requests an Apple linker map, locates the unique requested
`Name.framework/Name.tbd` or binary row, and hashes that exact file and path.
The ordinary native-source dependency probes independently identify any
framework headers actually included by declared C/C++ sources. Probe failure,
an absent or ambiguous map row, or a non-Apple host bypasses rather than
guessing framework search behavior. A link file that is not a content-complete
regular archive or relocatable object (thin
archives, linker scripts, shared libraries, unrecognized formats) bypasses
because its bytes do not determine its full contribution to the link.
Non-empty compiler/SDK/include/library search environment variables likewise
bypass: hashing `CPATH=/path`, for example, does not identify a transitive or
subsequently mutated header below that path. Narrowing any of these requires
establishing exact identity first; widening what the key trusts is never an
acceptable way to obtain a hit.

Cacheable builds still consume implicit C++ standard-library and platform SDK
headers/libraries selected by the native compiler. The bounded toolchain
identity treats those implicit resources as stable for an unchanged compiler
executable, compiler version output, selected target, and admitted toolchain
environment. This is an explicit non-hermetic boundary, not proof of every
system-file dependency; use `--no-cache` after mutating an SDK/toolchain in
place without changing that identity. Compiler-generated depfiles must cover
the generated GTI translation unit before this assumption can be removed.
Content-modeled runtime and vendor resources are also expected to remain stable
for the duration of one build. GTI compiles the loaded GTI source snapshot, but
it does not yet snapshot those native resources or reverify their identity
after linking; concurrent mutation is outside the current cache contract.

Verbose native command lines are presentation text. They retain the leading
`+ ` trace marker, and the remainder is encoded as a reproducible POSIX-shell
command; native execution itself always passes exact argument vectors without
a shell. The display contract does not claim compatibility with Windows
`cmd.exe` or PowerShell syntax.

Each manifest `[profiles.<name>]` table may set
`execution-profile = "single-threaded"|"concurrent"`; the selected value is
resolved through the shared analysis configuration into the plan's
`TargetInfo`, and the command-line option is an explicit project override.
The same table may set `disabled-warnings = ["unused-mut", ...]`; validated
command-line warning suppressions are unioned with that profile policy and
carried through the resolved build plan. Warning policy does not change emitted
program semantics. Warning groups and resolved dependency-warning policy join
the cache key; changing either forces frontend analysis under the new policy.
Cache hits retain the existing contract: they restore artifacts without running
semantic analysis or replaying its advisory warnings. Use `gti check` or
`--no-cache` to request fresh diagnostics without relying on artifact reuse.
Metadata schema 15 publishes the profile fields for every profile plus the
selected workspace and sorted package/dependency graph. The execution profile
selects static language policy
only; the independently selected runtime profile derives the target/runtime
`threads` capability. Public managed-thread and atomic operations require both
the concurrent execution profile and that capability.

### Dependency warnings

The selected package may silence GTI compiler warnings from other packages for
one profile:

```toml
[profiles.dev]
dependency-warnings = false
```

The Boolean defaults to `true` in every profile. Set it independently in
`[profiles.release]` or a named profile when that command should also be quiet.
Errors are never suppressed. Warnings in the selected package, including its
ordinary source includes, remain visible; use `disabled-warnings` or
`-Wno-<group>` when intentionally suppressing a warning group in your own code.

The driver resolves an immutable `PackageWarningPolicy` from the consumer's
profile and actual workspace package identities before source loading. It
filters only a `Warning` whose primary span belongs to an application
`SourceUnit` owned by a registered non-selected package. This covers local,
locked Git, transitive and workspace-member dependencies without guessing from
`build/gti/deps` path spelling. A selected package's own file under a directory
with that name is still its own code. Dependency-related notes do not hide a
consumer-primary diagnostic. Unowned sources, prelude/standard-library units,
synthetic bindgen packages and native-tool output are outside this policy.

Only the selected package's profile is authoritative; a dependency cannot
silence consumer diagnostics through its own manifest. Workspace `--package`
selection changes the selected identity, so a member's own warnings stay
visible when building that member. The LSP receives the same policy from
read-only `ProjectFacts` and applies the same primary-source classifier when
publishing frontend diagnostics. A dependency opened as its own project is its
selected package, not a globally muted directory. Manifest changes invalidate
editor snapshots. Direct compilation stays manifest-independent and keeps
dependency warnings enabled by default. Metadata schema 15 reports
`dependencyWarnings` on both profiles and resolved output plans.

Arguments after `gti run --` are passed as exact program arguments and become
owned values when the target uses
`main(int, std::vector<std::string>)`. In contrast, arguments after `--` in
direct compilation mode still belong to the native C++ compiler; run the
produced executable separately to supply its program arguments. This routing
rule is driver policy, while the typed `main` contract is compiler semantics.

`gti run --no-build` resolves the selected package, executable target, profile,
and host output path but deliberately skips dependency acquisition, bindgen,
build scripts, source loading, compilation, cache lookup, and publication. It
executes only an already present regular executable inside the symlink-free
managed `build/gti` subtree and fails with an I/O status when that artifact is
missing or unsafe. Compiler, optimization, execution-profile, configuration,
cache, keep-C++, and job overrides are rejected because they cannot describe or
validate an existing artifact. Warning-policy overrides are rejected for the
same reason. The command makes no freshness claim; it is an explicit
development escape hatch for running possibly stale output.

## Current Limits

The executable cache stores whole-program results within the workspace.
[Function rebuilds](#rebuilding-edited-functions) use a separate incremental
path. A whole-program cache hit alone provides no evidence of per-function
reuse or remote artifact sharing.
When a declared `-l` library cannot be resolved inside the declared search
directories, an ordinary LLVM executable can reuse its whole-program GTI
object on a later project build. The driver always recompiles the native
sources and relinks with the current system libraries. The managed
`compile-object-v2` record binds the compiler and LLVM identity, frontend
policy, target, source graph and macro file observations to a checksummed,
ordered object list. The
reader validates the expected object count, binary lengths and payload digest
before replay; malformed or truncated records are rebuilt. Only diagnostic-free
builds can populate this record. Test catalogs, embedding companions, compiled
imports, build reports and requested optimization outputs require their existing
build paths. The separate in-process frontend cache used by editor analysis is
not a project executable-cache entry.
Git dependencies support pinned full revisions only; mutable branch/tag
selectors and replacement/override authority are not implemented. Registry
bootstrap limits are recorded above; package signing, yanking, search and
multiple canonical versions remain deferred. Native dependency build programs
require explicit consumer approval, not arbitrary implicit execution. Cross compilation
selects a target, a native compiler pair, a sysroot, and a native triple, but
the GTI runtime archive and runtime headers are still discovered once for the
host toolchain, so a cross link needs a target-built runtime supplied through
`GTI_RUNTIME_LIBRARY`/`GTI_RUNTIME_INCLUDE`. `gti metadata` still reports the
host target, and `gti run`/`gti test` refuse a non-host target rather than
modelling a runner or emulator. `gti install` supports macOS and Linux only,
installs from a local project (not a registry or Git source), and installs one
target per invocation.
Earlier project-mode designs are archived in
[`docs/plans/archive/build-system.md`](../plans/archive/build-system.md).
Project and direct LLVM selection share the currently admitted executable
profile; they do not imply full-language backend promotion. Source-level native
C calls, generated embedding wrappers, automatic test dispatchers and further
families retain their owning backend admission gates. Debug companion production
consumes O-LLVM-15 metadata. On Darwin a debug cache entry must contain its
companion: metadata that suppresses it is corruption. Cold and cache-hit paths
validate companion ownership and source/output containment before publication.
They stage the executable and symbols, retain the previous GTI-owned companion
until the executable rename commits, and restore that companion if executable
publication fails. Each file/directory rename is atomic; the two artifacts are
not a simultaneous atomic snapshot. Native C/C++ provider compilation and its
dependency probes receive the same source-debug flag.
LLVM cross-target admission remains host-only pending initialized target,
runtime/sysroot and execution evidence. LLVM executable requests reject explicit
native target/sysroot policies and, on Darwin, `MACOSX_DEPLOYMENT_TARGET`,
`SDKROOT` or `DEVELOPER_DIR` overrides before cache lookup or publication until
the backend factory and runtime artifacts share a verified policy. Recognized
Darwin deployment options in final native-link arguments are rejected too,
including compiler minimum-version/target-OS options and linker forwarding
through `-Wl,` or `-Xlinker=`. A cache bypass alone would not make those
inconsistent objects safe to publish. This avoids
publishing a lower-deployment executable containing newer-deployment objects.
System-LLVM installed evidence does not
substitute for the pinned bundled-LLVM packaging gate.
The LSP consumes the driver-published project facts for host-target analysis and
supports a named editor profile, with source-based target inference. Explicit
editor selection of another workspace package, target, or cross target is not
implemented.


## Compiled library bundle foundation

The development API in `gti/driver/library_bundle.h` implements a bounded,
deterministic `.gtilib` byte container, an identity envelope, inspection by
validated decoding, and exact compatibility comparison. The container remains
independent of project builds and caches. Its object bytes are opaque: successful
decoding proves neither native-object validity nor GTI semantic consumability.
The [typed importer](#executable-typed-separate-compilation-profile) validates
the interface and bindings before native consumption. Project manifests can
select compiled targets and dependencies. Ordinary source uses `.gti`.
The engine embedding library retains its separate C ABI.

### Provisional wire format versions 2 and 3

All integers are unsigned 32-bit little endian. A blob is its byte length followed
by exactly those bytes; there is no padding, compression, timestamp, platform
permission, host-width integer or native structure dump. The complete layout is:

1. Eight bytes `GTILIB\r\n`, followed by the container version and envelope schema.
   Native libraries use version `2`, schema `1`. Native libraries with optimization
   MIR use version `3`, schema `1`. Generic modules use version `2`, schema `2`. Field 3 contains the declaration
   interface, dependent bodies and lifetime bindings. The project variant also
   carries the lexical evidence checked by the consumer.
2. Six blobs: toolchain SHA-256, canonical target triple, configuration SHA-256,
   runtime SHA-256, logical library SHA-256, complete source-input SHA-256.
3. One interface-metadata blob, limited to 1 MiB for native envelopes and
   68 MiB for generic envelopes carrying archived embedded inputs; empty for
   opaque container-only use. The generic recipe separately bounds syntax and
   embedded payloads as described below.
4. Dependency count, then pairs of logical library SHA-256 and complete dependency
   bundle SHA-256, sorted strictly by logical library identity.
5. Object count, then name/data blob pairs sorted strictly by name.
6. Version 3 adds a nonempty, length-prefixed optimization MIR section, limited to 8 MiB.
7. Exactly 64 lowercase ASCII hexadecimal bytes: SHA-256 of all preceding bytes.

Hash fields are exactly 64 lowercase hexadecimal bytes. The target is a
caller-normalized ASCII triple (at most 255 bytes); the codec checks its bounded
lexical form, not target support or normalization. Callers must derive identities
from independently resolved inputs; an artifact cannot authenticate its own
compatibility. `requireLibraryBundleCompatibility` compares all six identities
and the complete dependency set, independent of the caller's dependency order.
A checksum detects damage, not malicious replacement or an untrusted producer.
Registry/package trust and native object admission remain separate obligations.

Each dependency and object list is limited to 4096 entries. A native envelope
requires at least one nonempty object. A generic envelope has zero objects.
Objects are limited to 64 MiB each and the entire serialized
bundle to 256 MiB. Names are lowercase ASCII letters/digits/underscore/hyphen
followed by `.o`, at most 255 bytes, with reserved Windows device basenames
rejected. They are logical keys, never filesystem paths. The writer sorts without
copying object payloads; the reader rejects noncanonical ordering, duplicates,
self-dependencies, trailing data, truncated lengths, excessive counts/bytes,
unsupported versions and checksum mismatches. Errors have typed categories;
there are no newly allocated compiler diagnostic codes at this development API.

The API accepts/returns owned bytes and performs no I/O, extraction, subprocess
execution, or publication. This deliberately avoids symlink/overwrite races.
A future file adapter must bound the read before allocation, use private staging,
validate objects with the selected backend, and atomically publish through the
existing artifact layer. It must not reinterpret member names as output paths.
The bounded reader may hold the input and decoded copy simultaneously; lazy
validated views/indexing are a future measured improvement, not a present claim.

`library_bundle` tests the codec and compatibility contract. The design decision
and downstream proof obligations are discussed in [ADR 032](../decisions/032-compiled-library-bundles.md)
and the [archived separate-compilation design](../plans/archive/build-system.md#compiled-library-and-separate-compilation-stages).


### Executable typed separate-compilation profile

`gti/driver/compiled_scalar_library.h` provides an LLVM producer and consumer
for compiled GTI targets. Its development API names retain “scalar” for source
compatibility; project commands expose the typed profile through `gti-library`,
explicit artifact imports and `compiled-dependencies` edges to local or dependency-package targets.
C embedding retains its separate request and ABI. Runnable examples cover
[primitive APIs](../../examples/compiled-primitive-library/README.md),
[value types](../../examples/compiled-value-types/README.md),
[borrowing](../../examples/compiled-borrowing/README.md),
[namespaced APIs](../../examples/compiled-namespaces/README.md), and
[dependency builds](../../examples/compiled-dependencies/README.md).
[Type forwarding](../../examples/compiled-type-forwarding/README.md) composes
dependency-owned records and enums through multiple compiled libraries.

A library target can also select concrete methods or functions with owning
GTI types by qualified name in `functions`. For this profile the bundle pairs
the root module recipe with a target-specific object. For example, selecting
`Meter::take` compiles the matching concrete overloads, their receivers,
and the private helpers they call. Callers can receive an `expected<T, E>`
and own, move or destroy its active alternative using the usual GTI rules.

Consumers import the recipe and check source visibility, overload selection,
borrows, layout, cleanup and defined failure before binding verified calls to
the native definitions. Unselected bodies remain available for specialization
and inlining. The callable identity covers the module, exact declaration offset,
failure ABI and dependencies. Passive library storage referenced on both sides
has one linker identity. Active global initialization and TLS require additional
lifecycle support. Native closures that take function addresses, create native
callback adapters or perform virtual dispatch require shared code identity and
are rejected. The profile accepts standard-library dependencies with an
exact source digest, including the paths, call sites and content of embedded
files. Native code and imported bodies identify the immutable backing array by
its defining module and embed site. A mismatched dependency prevents admission.
A project recipe is checked as ordinary project input. Installed recipes use the
toolchain's existing authenticated library catalog.

The compiler-owned `CompiledScalarUnitBuilder::selectExports` projects either
explicitly selected root-module functions or the public declarations of the
root and its re-exported modules, including their exported overloads. Names may be
namespace-qualified; explicit exports and exports inherited from enclosing
namespace declarations are preserved. Reopening a namespace does not export its
private siblings. Functions must be nongeneric, without default arguments. Parameters and
results admit bool, char, fixed integers, float/double, concrete value records,
integral enums and checked references to those values; void results remain valid.
Constexpr functions, entry functions and unsafe/private capabilities reject.
A target may contain multiple source modules. Its exposed nominal closure can
belong to its root, public re-exported modules, or verified compiled
dependencies. Each public module retains its logical owner. There are at most 256
exported overloads and 64 nominal declarations per interface.

Qualified declaration names retain their complete namespace path, with at most
1,024 bytes and 64 identifier components. Same-leaf declarations in different
namespaces remain distinct. The virtual interface reconstructs namespace blocks
and emits collision-free, module-private type aliases at root scope. Record fields,
enum defaults and callable signatures use these aliases so relative lookup in a
shadowing namespace cannot change a producer-resolved type. Aliases carry no new
type identity or native wrapper; imported declarations still undergo canonical
metadata comparison. Nested class-owned types require owner metadata and reject.

Nominal metadata preserves each declaration's defining package, target and module,
qualified name, export visibility,
class/struct kind, field order/type/access/mutability, supported scalar constant
field defaults, enum underlying types and enumerators. Nested plain value fields
use the referenced record's generated default. Explicit defaulted constructors
retain their access. A sealed declaration-complete class summary retains these
constructors and the presence of other source members before executable
reachability pruning. Consumer-local designated construction is regenerated from
fields and does not become an exported source member. IDs are remapped into each fresh
compiler session. The producer and reachable imported lowered declarations are
independently projected and compared against the canonical metadata; source-session IDs are
never an ABI. Records require generated structural value lifecycles. Bases, custom
constructors/destructors, member functions, static members, stored references,
payload enums and generic definitions require further contracts and reject.
Field defaults are bounded resolved scalar constants or signed literals, not
serialized expression bodies. This includes finite floating literals and source
character literals; arbitrary runtime initializer expressions are not admitted.
Fields without initializers retain the same construction requirements in the
consumer. For example, a designated initializer must supply a required scalar
field even if later fields have defaults.

An automatically selected interface can include exported namespace or
module-scope `using` aliases of scalar values, supported records and plain
enums. Each alias records its qualified name and resolved target in its defining
module, so chains preserve type identity after producer sources are removed.
The reader accepts the earlier nominal metadata for bundles without aliases.
Reference aliases and modules exporting only types still require a source
interface.

Checked reference parameters preserve read/mutable access. A reference result
must identify exactly one whole reference parameter and its permitted access.
The producer's semantic/MIR return summary must agree; projected/conditional,
global and aggregate-carried origins reject. The virtual declaration publishes
that parameter as the result's region (`T&<a>` on parameter N), and ordinary
MIR loan rules check consumer
escape, mutation and aliasing. This does not yet export custom ownership/drop
recipes or a general lifetime dependency graph.

Callable metadata profile `gti.callable-interface.4` contains key-sorted,
length-framed records: persistent function key, result recipe, common nominal
metadata, borrow origin, parameter ordinal, access, inlining policy
(`default`/`hint`/`never`) and cold policy (`0`/`1`). Duplicate overload keys
reject even when results differ. `gti.nominal-interface.2` stores the bounded
declaration closure. Development codec entry points expose the same canonical
validation used by the importer. Unknown profiles, malformed/noncanonical records,
unresolved recipes and incomplete borrow contracts reject. No AST pointers,
numerical instance IDs or arbitrary source bodies enter the interface.

Profile `gti.callable-interface.5` adds a per-overload ambient-storage contract.
The producer can certify that a concrete function and its reachable helpers
have no hidden persistent-storage accesses. The importer binds that fact to
the exact native symbol and declaration before checking the caller's loans.
Passing a global by reference still borrows that argument normally. Unknown
effects, including private persistent state or an unresolved call, remain
conservative. Profile 4 supplies no storage proof. Both profiles work with
native-only library functions, including those marked `[[noinline]]`.

Profile `gti.callable-interface.6` also names, for each function that the
RFC 0021 check accepted, the numbering of its signature's lifetimes. Such a
function requires nothing of its callers beyond its signature: the producer
refuses to export one that does, because this profile has no source body and
its signature cannot say it. In an older interface, and for a function without
this field, the requirements are unknown. A producer writes the profile only
if it could determine at least one function.

Resolved source optimization policy is selected from the verified MIR export,
then carried in the compiler-owned binding. Export verification requires an exact
match to the source policy. Import facades remain ordinary bodyless declarations:
they do not acquire permission to author source-only attributes, and annotations
do not change type, borrowing or failure analysis. The validated import binding
supplies the LLVM declaration's policy; the producer applies the same mapping to
its implementation and external wrapper. The binding is sealed and its symbol
digest includes both policies, so a rechecksummed interface with changed hints
cannot match an old object. This is integrity/consistency validation, not a
cryptographic signature or a stable ABI. Eligible definitions can carry the
separate optimization MIR section described below. Unsupported library callable shapes remain unsupported.

Dependency-owned declarations retain their original identity when used as function
parameters/results or nested fields. The consumer requires the defining artifact
in the verified transitive dependency receipts and imports its virtual interface;
it does not duplicate that type in the forwarding library. Missing or inconsistent
owners, receipts or reachable layouts reject. Type dependencies receive private
virtual paths when the project graph supplied only a transitive artifact. Relative
imports preserve source-owner boundaries and quote relocated paths safely. These
ordinary imports do not re-export dependency names: consumers explicitly import
the defining interface when naming those declarations. Whole-module re-export
contracts and colliding fully qualified nominal names remain separate work.

`LoweredProgram` retains logical owner/source-unit bindings independently of
callable reachability, including a library used only for its types. Serialization
profile `lowered-program-v35` records these bindings. Wire metadata is validated
completely; concrete declaration comparison follows HIR reachability. An unused
import may lack an instantiated type or function, but every reached GTI declaration
must still bind to its exact validated callable contract. No new runtime adapter,
ownership rule or allocation is introduced by forwarding a nominal type.

The consumer validates envelope compatibility, dependency receipts and native
objects, then projects metadata into a virtual source interface for the ordinary
loader/parser/type checker. The loader's compiled-interface marker is part of
semantic cache context and analysis seals and cannot be authored in source.
Ordinary unresolved declarations still diagnose. Interface paths must be absent,
absolute and normalized. No facade or producer implementation source is written
or reopened by explicit artifact imports; unused imported declarations are valid.

After lowering, `CompiledScalarUnitBuilder` binds concrete exported and imported
instances together. The complete plan is sealed in `LoweredProgram` serialization
v34, including source-unit identity, nominal metadata, result recipe, borrow
contract and optimization policy. LLVM uses v4 SHA-256 symbols derived from the
complete callable contract. Older development metadata profiles require rebuilding.
An external wrapper preserves GTI's status/result/failure ABI; aggregate results
forward the caller's destination, and fallible bodies forward the original failure
record. Consumers do not infer purity, failure freedom or ownership from object
code. These symbols do not promise cross-version ABI stability.

Each bundle contains one `unit.o` and exact direct-dependency digest receipts.
Object validation checks relocatable format, target/layout, exact exported
symbols and unresolved symbols limited to declared imported GTI callables and
the selected runtime's C ABI services. The driver reads the independently
resolved runtime archive, verifies its bytes against the compatibility digest,
and obtains the canonical service inventory from its target-matching relocatable
members. A `gti_rt_` spelling is admitted only when that exact global definition
exists in the selected archive; arbitrary native and C++ implementation symbols
remain rejected. Thin archives are rejected before any external member is read.
The same check applies to publication, artifact import and automatic reuse.
The object's undefined-symbol table is the selected runtime dependency closure;
it adds no bundle-controlled allowlist or semantic capabilities. Existing
compiler/runtime identities pin this contract without a second metadata schema.
LLVM's target-library information additionally selects the bounded hosted
memory-helper family (`memcpy`, `memmove`, `memset`, `bzero`) used when lowering
memory intrinsics and aggregate copies. The ordinary final native link supplies
those C ABI helpers. This does not permit arbitrary additional native libraries.
Transitive imports contribute their objects without requiring a source facade.
Private namespace globals and class static fields are admitted when their verified
MIR initialization stages are `DataOnly` (implicit zero or `constexpr` constant),
with no active cleanup or native retirement. LLVM emits these as internal object
data. Linking each library object once gives all dependency paths the same storage;
each executable process receives fresh initialized data. No initialization thunk
or new serialized interface field is required, and storage identities do not
become exported APIs. Ordinary explicit initializers, even literal `= 0`, remain
executable initialization under the current semantic classification.
Class static fields require explicit initializers, so this currently admits
their `constexpr` constants; mutable counters use namespace globals without an
explicit initializer.
Executable program initialization, function-local lazy storage, TLS and hosted
producer entry remain unsupported.
Library-private allocation, printing and destructor cleanup can use the selected
runtime closure, including cleanup while a checked failure propagates to the consumer.
The final executable owns runtime initialization and links one matching archive;
libraries do not create an additional runtime instance. Exported ownership/type
restrictions are unchanged. The LLVM dependency walk treats selected library
exports as explicit entry roots, preserving their transitive calls and cleanup
without requiring unrelated imported bodies. Unmodeled indirect dependencies
and genuinely rootless units retain conservative admission. Imports that add
program initialization still require the separate initialization milestone.
Consumer cleanup and checked failure propagation
retain their normal behavior. The driver owns bounded reads, native staging and atomic
publication. Unsupported producer shapes use existing backend-limit diagnostics;
malformed artifacts use existing driver validation diagnostics.

Compatibility binds compiler executable, runtime archive, LLVM/backend ABI,
target/layout/CPU/features, optimization, execution profile and configuration.
One project build retains an immutable snapshot of each selected `.gtilib`.
Successful producer builds return their exact published bytes; cache hits return
the bytes whose compatibility, source fingerprint and object were validated.
The driver-owned `CompiledLibrarySnapshots` collection shares these selections
through dependency chains and diamonds. External artifact inputs are read once
on first selection. Later replacement or deletion of an artifact path cannot
silently change an already selected dependency; a later build selects afresh.
Selections are bounded to 64 paths and 256 MiB of aggregate bundle bytes, and
conflicting selections for the same normalized absolute path reject.

`CompiledLibraryImport::snapshot` supplies owned bytes rather than a filesystem
read; it is not an admission receipt. The normal decoder, compiler/runtime and
target compatibility, package identity, object validation and exact dependency
receipts are checked for every consumer. Source-target freshness still reads the
producer's source graph. This is an artifact-selection snapshot, not an atomic
snapshot of every source file, toolchain file or independently built target.

Logical package/target labels identify a library independently of interface edits.
Checksums establish integrity, not producer authentication. Explicit artifacts
need no producer sources; automatic source-target builds additionally compare a
source-graph fingerprint and exact dependency digests before reuse. The following
subsection describes that conservative freshness boundary.

`compiled_scalar_library_cost` and `compiled_primitive_cost` compare imported
calls with an equivalent external ABI baseline and record runtime, child peak
RSS, build latency and object/bundle/executable size. The latter includes a
by-value Point record. These allocation-free operations do not claim parity with
whole-program inlining or complete F5 performance acceptance.

### Cross-library optimization MIR

Compiled libraries keep the native definition of every exported overload.
The producer can also save the executable operations of a small concrete MIR
body under that overload's full ABI symbol. The optional section uses dense
body-local value slots and parameter ordinals. Consumers validate types, operand
order, result and policy against the imported interface, including unused rows.
The native-only encoding remains byte-for-byte compatible.

Optimized LLVM builds can specialize and inline these bodies at direct calls
without access to the producer's sources. Builds at `-O0` use the native path. Cold functions, noinline functions
and calls through function pointers also keep their native calls.
The existing debug-info and instrumentation restrictions on compiled artifacts
still apply. The profile covers straight-line arithmetic at every fixed integer width, including
wrapping, saturating and overflow predicates, as well as floating-point operations,
local bindings, bounded private scalar helper calls and one borrowed scalar or
plain record with directly addressed numeric fields. Field ordinals are checked
against the interface and resolved against the consumer's own record layout.
Reads see the latest assigned value. Stores become visible on the normal return.
A failed check calls the original native definition with the original state,
which preserves earlier observable writes and the producer's exact failure
report. Branching or looping bodies, arbitrary calls, multiple references,
ownership and custom cleanup currently use their native definitions.

### Precompiled standard library

The native Linux x64 and macOS arm64 toolchains ship compiled libraries in
`share/gti/precompiled-stdlib/<target>/<profile>/`. `cmath.gtilib` contains
the 21 runtime functions of `std.cmath`. `random.gtilib` contains the SplitMix64
seed expansion and the xoshiro256++ draw. Seeding returns four words by value.
The release artifact supplies the draw's MIR, so a caller can keep state in
registers across iterations after the engine implementation source is removed.
`std::random_device` uses the OS entropy backend. The public random module ships
its GTI definitions in `std_random.gtilib`.
The catalog packages 78 standard-library modules per target and profile.
Alongside the two native libraries, 76 bundles carry parsed declarations
and bodies, including the private dependencies of public modules. `std.assert`
is loaded from source so the application's `NDEBUG` setting controls its debug
assertions. `std.package` is also excluded from the precompiled catalog: the
source loader materializes its constants from the importing package manifest,
so installed toolchains never substitute the standard-library producer’s name
or version. The prelude and top-level re-export interface also load from source.
The producer encodes the parsed statements and
expressions before any application type or extent exists. At import the
frontend restores the bodies onto the declaration skeleton. Its usual generic,
constant evaluation, MIR borrow checking and LLVM code generation paths then
handle each requested substitution. Private helpers and iterator types defined
in the same module travel with it. Imports of other modules retain their
ordinary source and visibility rules. The template envelope has no native
object or producer-side concrete substitution. The installed module provider
checks an independent packaging receipt covering its
complete bytes before the source loader can resolve its imports. The full
artifact digest also participates in the consumer's build identity.

The inner `gti.template-unit.5` recipe also snapshots `embed_bytes` inputs.
Each record retains its authored keyword offset and literal spelling; repeated
uses share one archived payload. Records must be ordered and bounded; aliases
refer only to earlier validated storage. The source loader supplies producer bytes
under its usual ownership and containment checks. Project consumers reparse
the lexical witness and attest each record against an ordinary literal call.
Installed modules retain their independent packaging receipt. Neither path
resolves an archived asset name against the consumer filesystem: archived
bytes become the same compiler-owned static arrays as source-loaded inputs.
This also applies to declaration initializers visible in the skeleton. Removing
producer source and assets therefore does not change a valid consumer build.

Syntax metadata remains bounded to 1 MiB. Embedded payloads retain the source
limits of 16 MiB per input and 64 MiB per compilation, with storage aliases
counted once. The inner archive is bounded to 66 MiB and the project witness
and outer template interface to 68 MiB. Native scalar interface metadata keeps
its 1 MiB bound. Asset-only producer edits change the archived bytes and bundle
digest, invalidating consumer caches without changing source declarations.
The outer template envelope remains version 2, schema 2; older inner recipes are rejected
by the versioned decoder and rebuilt by the owning toolchain.

Ordinary single-threaded, hosted LLVM project checks and builds select the
development or release bundle when an import or re-export reaches the
module. The CLI selects bundles stamped for its executable. Applications that
embed the driver use the installed sources by default. An embedding host can
set `StandardLibraryLayout::useInstalledBundles` for bundles it produced;
the same identity and receipt checks apply. An executable can link installed native objects alongside inferred or
explicit project libraries. A project library producer never links these
bundles. It binds the toolchain package described below, or compiles its
standard-library dependencies from source. A producer can
use the installed-module configuration identity only
when every unit belongs to the toolchain and its configuration directives
neither read nor modify named flags. Application and dependency defines then
still participate in the consumer build's cache key. The compiler reads the
checked callable signatures and links the target object. The distributed
macOS arm64 object uses macOS 11.0, the first arm64 deployment target, for both
native code generation and bundle compatibility. An OS update therefore does
not invalidate that object. The shared declarations module supplies `constexpr std::abs` and
the runtime declarations in both modes. Toolchains retain the implementation
source for other profiles and source-based tooling.

Staging uses the installed compiler and runtime to build all targets offline,
one profile at a time, with up to four parallel target builds. After both
profiles succeed, it checks and runs an independent project with the
implementation sources removed. A
source-only toolchain repack rebuilds the bundles from the replacement library.
Bundle compatibility and the checks for each envelope apply before executable cache reuse;
the names and digests of the reached bundles participate in the cache key in
name order. An executable importing multiple installed modules shares one compiler/runtime
compatibility check. Unused bundles are never opened. Both paths hash the full
compiler and runtime files with the same SHA-256 routine used by the build
cache. Unsupported configurations use source.

To ship a native module, declare its library target and exports in
`cmake/stdlib-bundles/gti.toml` and place its source facade in
`cmake/stdlib-bundles/facades/<target>.gti`. The compiler embeds that catalog
at build time. Staging and release packaging use the same target inventory.
The facade re-exports the compiled interface and any source companion needed
for early constants or generic instantiation. For a class-template module,
declare the root in the same catalog, omit the selected native functions, and
let the producer generate the declaration interface from that root. Add a consumer that imports the
public module with the implementation source removed. For a hot function,
also check optimized code generation or compare source and packaged execution.

### Toolchain package of standard-library code

The bundles above save parsing. To reuse checked functions and native code,
the toolchain also ships a compiled package for each of `dev` and `release` at
`share/gti/precompiled-stdlib/packages/<target>/<profile>/std.gtilib`.
Each has its own checksum receipt and is an ordinary
package-profile library. Its project is `cmake/precompiled-stdlib`, and
`src/instances.gti` there is the list of what it contains: the functions it
calls and everything they reach. There is no rule about particular
standard-library types. A producer exports any instance whose source and type
arguments it owns or takes from the toolchain, and a consumer looks it up by the
same identity as any other package entry. An instance with a type argument
from an application or another package belongs to that program instead.

A build uses the matching package when it is an LLVM project build at
`-O0` (dev) or `-O3` (release), single-threaded,
with the capability to start threads and without debug information or
instrumentation, and it produces an executable or a package-profile library. `--no-cache`
makes no difference. Other configurations include `-O1`, `-O2`, test, debug and
instrumented builds, `gti check`, direct compilation of one file, the C++
backend and the language server. A host that embeds the driver opts in with
`StandardLibraryLayout::useInstalledBundles`.

Use requires all of the following. A failure of any of them selects the bundles
above in an application without compiled project libraries, and source
everywhere else. `gti build --verbose` then says why.

- The archive matches its `.sha256` receipt and was built by this exact
  compiler and runtime, for this target and configuration.
- Every standard-library source unit of the program, including its imports,
  is a unit the producer checked, with the same contents. A changed standard
  library, or one chosen with `GTI_STDLIB_PATH`, has no such match. Nor does a
  program that imports `std.package`, whose constants differ per program.

A function is therefore skipped only because this compiler already checked its
source. Its callers are checked against its declaration as for any
package entry. With a matching package, both library producers and executable
consumers read the same standard-library source declarations. This lets the
consumer match the producer's checked source closure even when module bundles
are installed. The optimized producer still leaves small bodies available
for inlining in the consumer.

The digest of the package is part of the identity of every library built
with it, so replacing it rebuilds them. A library producer binds the
package's functions and leaves them out of its own archive. `gti build --verbose`
reports how many functions the toolchain supplied.

The package is one object file. Its entries have hidden visibility, so a program
that links it, or any other package object, keeps only what it calls. The link
uses `-dead_strip` with `-export_dynamic` on macOS, and `--gc-sections` with
`--export-dynamic` and `-z nostart-stop-gc` on Linux. The export options make the
program's own global symbols roots, so neither linker removes one that nothing
refers to. The program can also find them with `dlsym`.

A build tree contains the package beside its compiler, at
`precompiled-stdlib/`, after the `gti_precompiled_stdlib` target (part of the
default build) has run. `cmake --build build-release --target gti` alone leaves
the old one, which no longer matches and is not used.
`GTI_PRECOMPILED_STDLIB=OFF` omits it.

Some functions still compile in each program: generated and defaulted
constructors and destructors, constructors that borrow, functions that return text with a lifetime contract, functions
with mutable or thread-local state, and those that call through virtual
dispatch. Semantic analysis of the standard library's own declarations and the
bodies it needs for constant evaluation also runs in each build.

### Compiled-library project requests

A project library whose root exports a generic class or function can supply its
interface and dependent bodies in the `.gtilib`. Its root declares an exported
module and can import named standard-library modules. Other project source
units, compiled dependency closures and configuration directives require
additional packaging support. Explicit native function targets keep their
native interface.

For project imports the artifact carries the source spelling erased from the
interface alongside the serialized body recipe. This includes comments and
whitespace that a macro can observe in its arguments. The ordinary parser
reads the reconstructed spelling in the consumer and retains its lifetime
bindings. The compiler compares that parse with the recipe before using it. The virtual
interface has application provenance and receives the same type, visibility
and borrow checks as application source. The installed toolchain can instead
restore its independently authenticated recipes directly. Neither route
requires the library’s implementation files or a list of future element types.

When a build selects a generic project dependency automatically, the compiler
can put its already checked instances in a package object alongside the source interface. The original exported generic declaration remains
available for new consumer instantiations. Explicit recipe targets and the
installed standard library retain their distribution formats.

When LLVM selects entries for the package object, it visits each constant at
most once per operand. A bounded table can reuse the complete portability
result and the shared storage roots found for the exact same LLVM operand
within that selection pass. Each use still checks the current instruction
before classifying access to those roots.

A registered interface at `<source-root>/lib.gti` supplies the default GTI
library. The target takes the package name, or the package name with a
`-lib` suffix when the executable already uses it. With no target table, a
plain `<source-root>/main.gti` supplies an executable. A named module at
that path is a source package root instead (see below).

The root's exports and re-exports select the public interface. Private
implementation imports contribute to the library object and its freshness
check. An executable can import its own library by module name. A direct
package dependency can import the default library with `import alias;`.
Both use the same project dependency builder. An application-only edit
reuses compatible library outputs. A consumer can dispatch through an interface
or pure virtual method while using a compiled library. The concrete override
supplies the implementation, so the abstract slot needs no imported symbol.

For a nonstandard root, declare a target with `kind = "gti-library"` and
`root`. A sole library target with an export-derived interface supplies the
default in the absence of a conventional root. A nonstandard target with a
hand-picked `functions` list stays independently buildable. To use it as
the default, or to select between several targets, set `[package]`'s
`default-library = "target-name"`. Set `default-library = false` to disable
automatic selection. A consumer may choose a different target via
`compiled-dependencies`; omitting `interface` binds the ordinary module
import to that target. Quoted virtual interfaces and distributed artifact
selections remain available.

Automatic compilation requires the bundle format to represent the complete
public surface. A dependency with unsupported public declarations or native
inputs can still be consumed from source. If the consumer directly imports a
private implementation file that also contributed to the library object, the
driver uses source for that library so both paths share its storage.
An explicit request to build that
library reports the unsupported interface. Read-only source checks can resolve
ordinary imports before any library has been built.

### Compiled packages with a source interface

A package that registers separate module implementation units and exposes a
conventional `src/lib.gti` gets a package-profile library by default. The
archive carries the mapping from each interface to its implementation units.
This also applies to packages fetched from the registry. An explicit library
target chooses its own profile, and `default-library = false` disables inference.

A source package has no `lib.gti` and no library target; `import alias;`
resolves to its registered `main` module. That module is its default library
root, a package-profile target named like a `lib.gti` library. Consumers
already import the complete source interface, which the package profile
archives verbatim, and it admits the package's native inputs and build
scripts. Its other registered modules are archived as submodules when the
root reaches them. A name collision with a declared target keeps the package
source-only instead of failing. As with other automatic libraries, a
package the producer cannot represent, such as one with bindgen imports or
a private file the consumer imports directly, falls back to source for that
package alone. Like Rust
crates, each package in an application's closure is then compiled once into
its own archive.

A framework can also select the package profile explicitly:

```toml
[targets.glazier]
kind = "gti-library"
root = "src/lib.gti"
library-profile = "package"
```

An executable writes `import glazier;`. The project driver builds the selected
target, reuses its `.gtilib` on subsequent app builds, and links its native
object. The package root can re-export other modules. The archive preserves
their source declarations so that nominal types, overloads, interfaces, macros,
generic definitions and borrow contracts retain their ordinary GTI meaning.
A source dependency uses its package manifest and lockfile. An application can
also distribute the archive on its own and select it with
`[targets.app.compiled-library]`. Set `package`, `target`, `path` and
`interface` as for other artifact selections. A consumer can use the ordinary
package import or quote the selected interface path. The producer verifies and archives independently importable public submodules
alongside the root. An import of the root exposes its own exports and explicit
re-exports. A consumer can import a submodule directly. The archive records the
module map, implementation units, dependency names and versions, and the bytes
read by `embed_bytes`. The consumer supplies the required transitive packages
and native link inputs. The compiler resolves embedded files against the
archived inventory and checks the imported GTI using ordinary package rules.
A local verification receipt for the exact archive permits native code reuse.
Without that receipt, the consumer generates code from the checked interface.

The compiler verifies the producer before recording its output. Reuse checks
the compiler, target, profile, sources, embedded inputs, dependencies and exact
artifact bytes. A warning-free verification of the same complete source closure also covers
unused concrete package bodies.

The producer indexes native entries by
the package identity, the active transitive source graph, the concrete
declaration and arguments, and the portable call contract. The archive's
verified symbol inventory is the index. An archive mounted at a new location
can use its own package-relative paths. Its other dependencies, configuration,
embedded bytes and compiler inputs must still match. The local receipt covers
the exact archive, including both the object and the index. Version 7 keeps
the package-relative native identity separate from the local verification
fingerprint. A direct submodule import can use that index when the current
transitive unit fingerprints are a subset of the verified producer graph.
A detached import recomputes its package-relative identity from its full
archived root. Older archives without the native identity take the ordinary
body path.

Version 8 records a digest of a checked result's parameter or receiver
suppliers, their access modes and the complete dependency contract. Semantic
analysis defers a borrowing body only when the signature reconstructs that
digest. Contracts that need concrete field or enum identities still require
semantic analysis. HIR can match their resolved field paths and alternatives
against the native entry. Global return places, restored references and
unresolved proofs require the source body.

Version 9 also records which inputs a function's result may hold, which inputs
hold another after the call, and whether the producer could determine all of
them. A caller's borrow checking combines these facts for the functions it
reaches through any number of calls, so a bound function must answer as its
body would. A function that returns a reference or other borrow and reads values
held by one of its inputs' storage has no native entry, because callers also
inspect that body.

Version 10 adds a row for every entry with what its body requires of callers
beyond its signature (LC-7 of RFC 0021). The row holds pairs of positions in
the signature's list of lifetimes, the first outliving the second or being
`static`, and a digest of how those positions are numbered. A row can also say
that the producer could not determine this. The rows are only a format so far:
no producer runs the RFC 0021 check, so every row is undetermined, and that
check reads none. It lowers every body from source, a package's included. A
call to a body without source cannot be judged yet. A call through a
`virtual` or `extern "C"` declaration uses the declared signature alone and
needs no row. An archive of an older
version binds no entries.

A row also depends on the rows of the functions its body calls, in the same
package or another. Checking callers again when such a row changes is not done
yet. An application's records of its last build have a place for the row beside
each function's other facts.

A native entry can also name globals and thread-local variables of a package.
MIR computes the transitive read and write set. It is the summary a consumer
derives when it checks the same source body, so binding the entry admits the
same programs as compiling it. Raw dereferences and native callees keep their
explicit unsafe obligations in both forms. LLVM independently follows direct
calls and accesses, including cycles, and emits an entry only if the summary
covers what the code can reach. A summary may say that the function can access
any storage. A function-pointer invocation has this effect in a checked
package because the consumer can supply targets absent from the producer.
The producer repeats the ambient loan check with that effect and leaves
functions with conflicting internal loans on the source path, including
their transitive callers.
If a summary makes borrow checking reject the caller, the program is judged by
the package's sources instead, which say which part of the storage is used.
An artifact build can first lower source bodies from its current semantic
analysis. When the MIR audit identifies every package function contributing
the conflicting storage access and their source bodies are available, the
frontend rechecks those functions while retaining unrelated bindings.
Otherwise it retries all package sources. Concrete instance discovery must
complete every body it needs through ordinary late demand, and the source
MIR must pass the full verifier. Incomplete demand, a remaining rejection or
a diagnostic triggers complete source analysis. With partial application
records the frontend starts fresh semantic analysis for the selected bodies
because the previous pass can omit code and assume earlier call targets.
If checking needs all package sources, the driver discards the partial edit
and checks the original inputs. Without package bindings the partial graph
would lose the roots of edited functions that are never called.

Only a clean retry of all package sources can set the next-build preference.
A selective retry retains other package bindings. The hint only selects the
order of analysis. It still checks the current source, and a failure or diagnostic
from the preferred route sends the request through the ordinary package-first
path. Partial builds from application records use their own checked closure.
The application retains its initialization plan, including cleanup. Matching weak definitions coalesce into one storage
location, so writes from either side are visible to the other. A missing
or ambiguous root, or storage without a name of its own, such as a static member
or an internal global, prevents reuse of the affected closure.

Before demanding a body, HIR discovery looks up the resolved instance. A hit
installs a signature, including its parameter bindings, and leaves MIR to
check the caller against conservative declaration effects. Lowering confirms
the final concrete identity again. A checked package definition carries
separate provenance in MIR so a temporary argument still requires a verified
GTI target, an exact parameter, a call-scoped loan and a non-escaping result.
A scalar facade's storage proof cannot stand in for that provenance. The producer adapts a proven infallible
definition to the ordinary fallible declaration ABI. Direct calls within the
object share private definitions. Exclusions propagate backwards through the
call graph, including cycles. References to unbound storage, virtual dispatch
and nonportable operations keep their callers on the ordinary path. A call
through a function pointer and the adapters that turn a function into one are
portable, as are C callbacks and the bodies of unsafe functions, whose
obligations stay with their callers. A call to an extern C function declared in the package's source
closure is portable too: the object imports that symbol by name, the archive
lists those imports, and every verification of the object admits exactly them.
The application's native link supplies them as it does for the same calls
compiled from source. Immutable data the closure reads, such as string literals and failure
locations, is copied privately into the object, and branch weights and
intrinsics that lower without a library call are kept. A text contract is
bound with the same proof the ordinary lowering attaches, and only when the
declaration's facts are complete. A missing or ambiguous identity, a new
specialization, or a return borrow contract that needs body-local places also
requires ordinary checking.
An optimized producer leaves some definitions without an entry, so that its
consumers compile and can inline them. The rule is rustc's: a function that
stays under 100 LLVM instructions with everything it calls inlined, and every
generic instance. Unlike rustc, a package keeps entries for instances over its
own types, such as a `std::vector` of one of its classes, and for instances of at
least 400 instructions. A consumer would compile the same code again, and inline
neither. Other instances always compile in the consumer, so the speed of a loop
over a `std::vector<int>` does not depend on which packages also use one. A
development producer has an entry for every definition that can have
one.

A consumer never generates LLVM text to decide whether an entry matches. In
incremental development builds, package specializations are partitioned by
source independently of app functions, so a change confined to the app can
reuse their object files. With at least six code generation units, the
backend also separates generated helpers and library support functions
from application definitions. It divides the remaining units between support
functions, grouped by symbol, and package code, grouped by source. A new
standard library specialization can leave other support units untouched.
It checks each unit's contents before reusing its object. Changes to a
public signature or a dependency
invalidate the corresponding evidence and recheck affected calls.

Package archives also carry checked copy, move, borrow and transfer properties
of concrete classes. Consumers compare these against their resolved class
declarations before reusing them during body checking. A concrete instance
can also reuse a top-level, nongeneric class's properties when its sealed
catalog and final lifecycle agree with the producer. Instances requested
during registration may see only an early class identity. Missing or
conflicting facts require structural analysis.

The archive records portable call requirements inferred from function bodies,
HIR full-expression assignments, and separate receipts for MIR structure and
loan checks. A locally verified producer may include executable MIR for checked
constexpr functions, constructors, and procedural macros. The consumer verifies
the restored program and evaluates it with the current arguments and limits.
A consumer imports these records only with a matching local archive receipt.
When the package root is present, its complete import closure must match.
The package build also verifies independently registered public interfaces.
Their unit digests cover direct submodule imports both on their own and
alongside the root. The native entry inventory stays scoped to the root.
The consumer walks all imported package units, their
transitive imports, module implementations and the prelude. Every row must
match, including its source, embedded inputs, configured tokens, owner,
outgoing edges, implicit roots and compile limits. Missing evidence or a
path back to the application entry keeps ordinary source checking.

The bounded staged-program section can also hold expanded syntax for calls
written inside the package. Both the invocation and the macro definition
must belong to the same authenticated archive and its matching units. The
key includes both source locations, the grammar, compile limits and written
token input. The consumer parses the tokens again, rebinds hygiene, charges
execution and syntax budgets and checks the result in the caller. A cache
miss executes the macro normally. Staged MIR and syntax encode consecutive
repeated source names once. Older encodings miss.

The producer checks unreachable bodies in transitive source dependencies too.
Matching these units covers only that scheduling decision. Their symbols
and contracts still belong to their respective packages. A dependency with a
default library, including a source package, is compiled to its own archive
first, so its units carry its own checked contracts and native entries rather
than only this schedule. Only a package that opted out with
`default-library = false`, or fell back to source, stays in this state. Each query checks
its own inputs. The consumer registers the portable call requirements up
front and checks eligible ordinary function bodies when demanded by a
caller, an initializer or concrete instantiation. Functions whose borrow
facts refer to producer-local symbols use ordinary analysis. A row also
records whether the producer exported the definition's only instance as a
native entry with no persistent storage effect. Such a row carries every
fact a caller reads: it has no callable contract, text contract, or result
that can return a moved borrow-carrying parameter. Bounded analysis then
neither analyses a reached definition of that kind nor demands its callees,
and HIR binds the entry. If HIR cannot bind it after all, late demand
analyses the body like any other. Detached
packages, audits, and complete checks use the
ordinary source path. The final program goes through interprocedural borrow
and lifetime verification.

A producer may also select a specific set of exported functions explicitly:

```toml
[targets.numbers]
kind = "gti-library"
root = "library.gti"
functions = ["choose"]
```

`gti build numbers --release` publishes `numbers.gtilib` beneath the ordinary
profile/target output directory. `functions` contains 1–256 unique identifiers,
optionally qualified by namespaces with `::`, such as `geometry::choose`.
The root must declare a module interface. This profile automatically
selects LLVM when no backend override is supplied, retains all application
bodies for verified export binding, and rejects unsupported source signatures.
The target is not runnable or installable as an executable. Self-contained
producers cannot declare native inputs, build scripts or bindgen imports.

An executable or another compiled library can explicitly select a distributed artifact:

```toml
[targets.app]
kind = "executable"
root = "main.gti"

[targets.app.compiled-library]
package = "compiled-numbers"
target = "numbers"
path = "dependencies/numbers.gtilib"
interface = "api.gti"
```

The consumer source imports `"api.gti"`. The artifact path is relative to its
manifest and must name a regular `.gtilib` file; explicitly selected artifacts
may live outside the consumer package. The virtual interface must be an absent
`.gti` path inside the package after canonical resolution. The artifact's
package/target identity must match the manifest selection. Neither the virtual
interface nor the producer source is written to disk by import.

Several independent bundles use repeated tables instead:

```toml
[[targets.app.compiled-libraries]]
package = "left-package"
target = "left"
path = "dependencies/left.gtilib"
interface = "left.gti"

[[targets.app.compiled-libraries]]
package = "right-package"
target = "right"
path = "dependencies/right.gtilib"
interface = "right.gti"
```

The singular and plural forms are mutually exclusive. A plural list contains
1–64 libraries, with distinct package/target owners and canonical facade paths.
The combined interface contains at most 256 declarations. Every bundle is
validated even when its facade is unused; unused selections are allowed. Each
virtual module has a distinct logical-library-derived identity. Ordinary source
visibility and overload ambiguity still apply when several facades are imported.
The immutable `compiledImports()` list is canonical; legacy singleton accessors
reject multi-import requests instead of silently losing inputs. Metadata emits
`compiledLibraries` and retains `compiledLibrary` for singleton compatibility.
A producer records each direct dependency by logical library identity and SHA-256
digest of the complete bundle. Consumers must select the complete artifact
closure, with exact receipt matches and one bundle per logical owner. Missing
dependencies, conflicting digests and dependency cycles reject before frontend
entry. Runnable independent-library coverage is in
[`compiled-libraries`](../../examples/compiled-libraries/README.md) and
[`compiled-primitive-library`](../../examples/compiled-primitive-library/README.md).

`ProjectBuildPlan` carries resolved identities, function selection and bounded
artifact inputs into immutable `ExecutableBuildRequest` values. CLI code only
constructs the request and presents the result. The driver reads at most the
256 MiB aggregate bundle limit, rejects incomplete/growing reads, uses the
scalar compiler path once for all imported facades, and links validated object bytes from the private output staging
directory. Producer publication and consumer linking retain the managed-output
and atomic-replacement rules: a failure preserves the prior good artifact,
outputs cannot overwrite any selected bundle/interface, and staged imported
objects are removed on success or failure.

A compiled dependency can select a library target in the current manifest:

```toml
[[targets.app.compiled-dependencies]]
target = "numbers"
interface = "api/numbers.gti"
```

To build a library target from another package, set `package` to a direct
dependency alias from the importing package's manifest. For example:

```toml
[dependencies]
math = { path = "../arithmetic" }

[[targets.app.compiled-dependencies]]
package = "math"
target = "numbers"
interface = "api/numbers.gti"
```

The application imports its generated interface (for example
`import "api/numbers.gti";` from a root beside the manifest). The resolver uses
the same locked package graph as a source import. A producer resolves its own
aliases and source modules. The build writes foreign artifacts under
`build/gti/packages/<package>/<profile>/<triple>/` in the consumer workspace,
including when the producer comes from a read-only dependency cache.

Both executables and compiled library targets accept these tables alongside
explicit artifact selections. The reusable project resolver constructs a bounded,
immutable dependency DAG, rejects cycles, non-library targets and conflicting
owners/facades, and returns each dependency once in topological order. Build and
run commands execute those plans through the ordinary driver before the selected
target. Shared transitive objects link once; only directly selected interfaces
enter the source graph. Metadata exposes the declared source edges as
`compiledDependencies`. Each edge identifies its target and, when present, its direct dependency alias.

Successful library outputs are reused when their compiler/runtime/configuration,
complete loaded source graph, export selection and direct dependency digests still
match. Reuse reads and hashes source inputs, validates the existing bundle and
native object, and avoids semantic analysis and native emission. A dependency
change rebuilds its parents; missing or corrupt generated artifacts rebuild from
available source. A failed dependency stops the application build and preserves
the failing target and application outputs; previously completed prerequisites
remain published. Explicit artifacts still require no producer source.
The [`compiled-dependencies`](../../examples/compiled-dependencies/README.md)
example and `tests/slow/project/compiled_dependencies` gate cover a diamond graph, freshness,
receipt mismatches, failures and source-free distribution of the complete closure.

Consumer requests retain whole-program cache bypass; compiled library output reuse
is reported as a cache hit only after those complete checks. Build reports,
`--emit-mir`, debug/instrumented builds and artifact-aware LSP
analysis need follow-on query/provenance support; unsupported CLI requests
reject explicitly. Ordinary source projects and direct compilation retain their
existing paths. The `compiled_library_project` gate owns the runnable project
example, deleted-producer execution, consumer-only edits, manifest identities,
bounded inputs and failure/publication controls on both native platforms.


### Read-only compiled-library checking

`gti check numbers --release` validates a scalar producer's selected exports,
source semantics and lowered binding contract without producing
a bundle. `gti check app --release` validates a consumer against its explicitly
selected artifact closure, including when the complete producer source tree is absent.
For source target edges, check requires previously built artifacts and diagnoses a
missing bundle with a request to build it. Checking never builds dependencies.
Use the same profile and configuration as the distributed artifact: compatibility
remains exact, including optimization. Ordinary check's CLI option rules remain
unchanged; select profiles rather than adding optimization override flags.

`checkCompiledScalarProject` consumes the immutable `ProjectBuildPlan` and
resolved `ToolchainLayout`. It shares bounded file reads, metadata decoding,
compiler/runtime/configuration checks, native object admission and virtual-source
preparation with the build path. The imported graph marker reaches the same
frontend, and both producer and consumer reuse the compiler-owned scalar binding
projection. A validation-only backend verifies the bound lowered program and
returns no public artifact. Checking neither constructs the LLVM emission backend
nor invokes a native compiler/linker, writes a facade, publishes an object or
bundle, creates a build/cache directory, or replaces an existing output.

Checking returns `CheckResult` with owned diagnostic sources. Frontend failures
retain their ordinary structured diagnostics; lowered profile failures retain
the existing backend limitation diagnostic and use `ValidationFailure`.
Artifact/configuration failures use `ArtifactFailure` with a driver message.
The ordinary source-only checker still uses its existing frontend path.

This is source and artifact-contract validation, not certification of successful
native emission or linking. Producer native-object admission still runs when a
bundle is built, and consumer native dependencies are linked only by build.
Checking does not execute build scripts. Producer native inputs/scripts remain
unsupported; compiled-library checks with bindgen imports reject before any
binding generation. LSP snapshot ingestion, provenance reports, emitted MIR and
automatic dependency/cache orchestration retain their separate prerequisites.

## macOS application bundles

On macOS, `gti build game --release --bundle macos` builds the selected
executable and publishes a sibling Finder application. Declare the metadata
on the executable target in `gti.toml`:

```toml
[targets.game.macos-bundle]
name = "Example Game"
identifier = "org.example.game"
icon = "art/game.icns"
resources = ["data/levels.json"]
```

The name and identifier are required. The optional icon is copied to the
resource root and other files retain their package-relative paths inside
`Contents/Resources`. The driver generates Info.plist from the target and
package version, copies the executable, and applies a local ad-hoc signature.
Packaging runs on cache hits so resource-only edits are reflected. A failed
packaging step preserves the previous application. Third-party dynamic library
embedding, Developer ID signing and notarization are separate distribution steps.
