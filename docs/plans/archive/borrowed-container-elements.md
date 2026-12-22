# Shared borrowed container elements: implementation and acceptance

Status: shared-element stage validated locally; reconciliation with current main
is under validation for integration. This is the
owner-authorized shared-element stage of [RFC 0003](https://github.com/lang-gti-official/rfcs/pull/3),
stacked on the lifetime/MIR work. The starting compiler commit is
`2ac3358f0909295a7305bc851aab1e3a30a6c60f`. Passing checks below are focused
contributor evidence, not release or full-suite validation.

## Delivered behavior being validated

Ordinary source-defined owners can retain shared dependencies belonging to
several external objects. Safe reads preserve those dependencies; copying a
value does not erase them. Replacement, copies, branch/loop joins and helper
calls use MIR dependency flow rather than special treatment of a public
container name. The same mechanism admits dynamic text views and unrelated
records containing shared references in `std::vector` and fixed-array literals.

Owner-aware construction, relocation and reads carry an exact typed owner.
Raw addresses alone cannot establish a checked owner or make stored contents
ownerless. LLVM consumes verified lifecycle and owner facts. The storage
provider remains responsible for the raw validity and resource obligations
specified in [ownership and lifetimes](../../language/ownership-and-lifetimes.md#standard-library-storage)
and [raw pointers](../../language/raw-pointers.md).

## Acceptance ledger

| Requirement | Owning evidence | Current result |
| --- | --- | --- |
| Local replacement, copies, joins and retained owners | `gti_test_ui` (`borrow/retained-storage`), `mir_borrow_audit` | The current candidate passed all 379 native acceptance/rejection cases (547.02 seconds), including loop-copy dependency retention, observing cleanup, restored-reference aliases, moved-owner cleanup, reference helpers and packs, record replacement, fixed arrays and iterator compositions. Admitted programs execute on LLVM O0 and O3. |
| Generic user storage, vector growth, aliases and checked reads | `ownerless_text_contracts`, native matrix, example 194 | The final candidate passes all 99 named owning tests (565.60 seconds), including the corrected forged-MIR expired-dependency fixture. Reference-payload semantics (91.48 seconds), view fields (534.08 seconds), editor recovery (12.09 seconds), construction cleanup (16.04 seconds), native smoke and example 194 also pass. |
| Fixed-array literals, nested arrays and indexed copies | Native array cases and `testBorrowedArrayCleanupContainment` | Focused LLVM O0/O3 and independent forged-transfer rejection checks passed. |
| Observing cleanup and partial failure | `object_construction_runtime`, array and vector cleanup fixtures | Array, vector and existing raw/owned/reference cleanup profiles passed at O0/O3, including failed construction. An additional owner-scope safety gap was found: an observing destructor could run after its referent died. The repair preserves known retaining stores through incomplete effect summaries and expires observing dependencies at owner scope exit. Production O0/O3 regressions now reject observing cleanup after owner scope exit, allow passive cleanup, and pass the array/vector partial-failure cleanup harness. |
| Constructor and returned-view composition | Declaration tests, `testDerivedCarriers`, native constructor cases | Original iterator-copy and identity-relay reproducers compile and execute at O0/O3. The two-owner factory return and its forged wrong-owner/duplicate-field checks pass. The affected full suite previously failed only that repaired factory case. |
| Failure-safe LLVM placement of fresh payloads | `llvm_admission`, `payload_fresh_class_operands_runtime` | Fresh enum initialization/replacement and the fresh-payload runtime harness passed O0/O3. The owning admission test exposed a restored-reference return liveness regression; its isolated frontend reproducer passes the return-statement attribution repair, and the full LLVM admission suite plus read-only/mutable restoration runtime regression now pass. |
| Editor diagnostics and recovery | `editor_mir_diagnostics_lsp` borrowed record/vector/array cases | Final diagnostic and repair tests pass. Five paired samples with the same baseline standard library measure cold diagnostics 38.20 → 41.13 ms (+7.7%) and repeated-edit diagnostics 68.01 → 70.73 ms (+4.0%); frontend work invariants pass. The script's `targetMet` flag requires a 30% speedup for an earlier optimisation task and is not this feature's acceptance threshold. |
| Compiler integration | `compiler_pipeline`, native smoke | All 241 compiler tests pass across frontend, declaration, ownership, compile-time, diagnostics and end-to-end suites (1,048.58 seconds), with exact manifest census verification. The lifecycle query uses the existing nominal recurrence guard and memoizes repeated branches. Reference-pack lanes preserve ordinary reference-formal content-entry rules. All scheduled library integration checks and native smoke pass. |
| Runtime, allocation and compiler costs | Paired compiler benchmark and standalone allocation probe | Final measurements are below. These are measured costs of this stage, not a claim of full-platform CI or universal runtime parity. |

## Final measured costs

LLVM 23.1.2, macOS arm64; unchanged baseline
`2ac3358f0909295a7305bc851aab1e3a30a6c60f`, final candidate snapshot
`951a9f533f11021f25502d0ff082a114ff9c402d30432a724b9a5590c8b54df1`.
Remote run `run-c6c680b75c97478690c163161947ebf2` passed every scheduled step.
Production sources and tests match the measured snapshot; subsequent edits
only update documentation. Retained evidence is in
`/private/tmp/gti-borrowed-lifecycle-completion-results`.

Runtime uses 15 alternating samples per workload. Ratios are candidate/baseline;
all upper bounds are below the owner's 10% runtime threshold. Digests match.

| Workload | Median ratio | Paired bootstrap 95% interval |
| --- | ---: | --- |
| Vector growth | 1.0382 | 1.0362–1.0418 |
| Reserved vector | 0.9997 | 0.9916–1.0029 |
| String growth/search | 1.0556 | 1.0495–1.0592 |
| Owned allocation | 0.9982 | 0.9884–1.0075 |

Executable sizes differ by at most 32 bytes. Compiler peak RSS increased by
13.6–37.4 MB in these four builds. Five paired compilation samples for vector
growth, owned allocation and string growth/search cost respectively 2.40×,
2.91× and 2.02× baseline. This is a substantial compiler-analysis cost; runtime
acceptance does not imply compile-time parity.

The final allocation probe at both LLVM O0 and O3 reports 4,099 allocations
and frees for owned copies (491,616 requested bytes), versus three allocations
and frees for borrowed views (65,632 bytes), with equal digest 385024.
The independent allocation-interposition control passed before these runs.
The separate path-storage timing probe uses 34,085 rounds and 15 alternating
samples: owned copies take 2.834838 seconds, views 0.118797 seconds (4.19%),
with equal digest 13123543040. These are different ownership contracts:
views require their input strings to remain alive, while owned copies do not.

An unrelated language-server process occupied one core during measurement;
this is not an idle-machine claim. Recorded load and raw samples accompany
the results. Intervals quantify observed timing variation, not all possible
machines or workloads. The retained evidence includes `Testing/borrowed-performance/paired.json`,
`Testing/borrowed-compile-cost/evidence.json`, `Testing/borrowed-editor-cost.json`,
`Testing/allocation-evidence.json` and `Testing/owned-view-runtime/evidence.json`.



The runnable entry point is [example 194](../../../examples/194-borrowed-containers.gti).
The native harness contains both acceptance and source-diagnostic rejection
cases; parser errors, internal errors and unrelated admission failures do not
count as owner-protection evidence. MIR tests also mutate proof metadata and
require independent rejection.

## Explicit boundaries

- Elements with exclusive dependencies remain rejected.
- Borrowed fixed-array initialization and indexed reads are covered; indexed
  replacement of a text element retains its existing ownerless-input restriction.
- Direct indexed value copies can retain external owners independently of
  container storage. Adapter-derived copies conservatively retain the physical
  container borrow as well; independence through every adapter remains work.
- Generic construction of dynamic text fields in a class with a user-defined
  destructor remains rejected. Reference-bearing records with observing
  destructors are covered separately; these are different publication paths.
- Consuming iteration requires an independently owned, relocatable result.
  Shared borrowed elements use ordinary iteration and checked indexed reads.
- This stage does not claim RFC M5 associative-container admission or complete
  M6 support for every returned/nested container shape. Existing unsupported
  escape shapes remain diagnosed. Their generalization needs its own complete
  lifetime, cleanup and caller-substitution proof.

All planned correctness, cleanup, example, allocation and performance gates
for this bounded shared-element delivery passed on the final candidate.
The explicit boundaries above remain unsupported; this does not claim the
whole RFC is complete, or that the local implementation has been published,
integrated or released.

## M6 part B1: several result regions and constructor stores

RFC 0003 slice M6 is split between returned containers (part A: the callee
return check and caller loans for container and opaque results) and part B,
which adds per-path precision for results with fields. B1 needs nothing from
part A and covers:

- By-value results naming several regions. Each stored-reference path of the
  result is supplied only by its own region's parameters, so
  `Pair<a, b> make<lifetime a, lifetime b>(int&<a>, int&<b>)` is accepted,
  callers keep exactly the named suppliers borrowed, and swapped or unnamed
  suppliers are GTI-S2127. MIR verifies each narrower per-path claim against
  the reconstructed return flow. A claim it cannot reconstruct is refused
  (GTI-S2127), not trusted. Every factory with two distinct regions was
  GTI-S2085 before.
- A return borrowing a parameter that no result region names, from a region
  several parameters share, is GTI-S2127. It was an internal error.
- Constructor declared stores into the object. A read-only reference
  parameter in one of the class's regions may have its referent kept in the
  object, such as in a container field's element. Each construction then
  keeps the argument borrowed. An element of a local container cannot be
  such an argument (GTI-S2045), as for a `mut` method. This applies only to
  classes without a stored reference field.
- Such an object fails closed at a container: passing it to a `mut` method
  whose stores the analysis cannot follow (`push_back`, `insert`) is
  GTI-S2045. This lifts once part A's transfer (#1202) moves a value's
  borrow groups into the container it is stored in. Assigning it to an
  element or a field reached through one, passing it to a `mut` reference
  parameter (`std::swap(t, v[0])`) and allocating it
  (`std::make_unique`, `std::make_shared`) are GTI-S2045 for the same
  reason: `std::exchange` or `std::swap` could move it back out of the
  element without its borrow. Part A also owns the same loss
  for a `mut` method's store (`Idx2<_> i{}; i.add(x);
  v.push_back(std::move(i));`), which main accepts.
- A borrow read through an element such an object stores also fails closed
  (GTI-S2045), because MIR cannot tell which constructor argument the
  element borrows. Base rejected the construction itself (GTI-S2045), so
  neither restriction removes an accepted program.
- Written-region flow. Arguments, field assignments, local initializers and
  returned values must outlive the destination's written regions
  (GTI-S2127). This checks the element a constructor stores, and each part
  of a by-value parameter with several regions, which now supplies only its
  own region's result parts, including through an inferred, typed or
  reference local, a getter or a generic relay (`T gid<T>(T)`): MIR follows
  each part to the owner it came from, using a callee's own shown flow when
  its contract is wider. Before this change both were unchecked:
  `swap_parts(Pair<a, b> p)` returning `Pair<a, b>(p.second, p.first)` was
  accepted and could leave a dangling reference.

The tests are in `tests/ui/borrow/multi_region_results` and
`tests/ui/borrow/constructor_declared_stores`.

Part B2 builds on part A's caller loans and stays unpublished until part A is
integrated. It covers aggregate, nested and by-value container results, a
container moved through a by-value parameter and returned, and container
results with several regions. The following are still rejected:

- Results with several regions that are relayed through a recursive call
  or a virtual call. B1 accepts those wrapped in another constructor or
  relayed through a generic by-value function.
- Method results that mix a class region with a region of their own.
- Constructor stores of `mut` references, or of elements whose destructor
  reads the borrow.
- Returning an object built through constructor stores, borrowing
  through an element it stores, or pushing one into a container.
- A carrier whose second part borrows a container element keeps the
  container borrowed for the binding's whole scope (GTI-S2017). Before this
  change the `make(x, ys[0])` form was GTI-S2085 and the constructor form
  (`Pair<_, _> p{x, ys[0]};`) an internal error.

## Integration reconciliation

The local stage was completed at `248de0e9d`. Integration merges main at
`3d342f75b`, retaining its constant-allocation provider, counted-view narrowing
and improved source diagnostics. Owner-aware storage operations use the same
MIR constant evaluator as the existing raw storage operations: owner witnesses
remain verified metadata, constructor arguments exclude the witness, and
initialization/relocation preserve the live/vacant storage checks. The source
wrappers retain main's `constexpr` declarations. The combined candidate is
being revalidated, including the existing compile-time/runtime container
fixtures; the measurements above describe the pre-reconciliation candidate.


### Integration blockers (2026-11-16)

PR #425 was kept in draft after the first integration check. The reconciled
head `537a058de` passed `constexpr_owned_storage_runtime`,
`constexpr_owned_containers_example`, `view_fields`,
`object_construction_runtime`, `reference_payload_semantics`,
`ephemeral_carrier_mir`, both operator-place composition suites, and
`mir_carrier_flow`. However, `compiler_pipeline` fails the portable `import
std` case and `ownerless_text_contracts` reports 28 failed assertions.
The pre-reconciliation results above do not certify this combined head.

The failures span retained-input publication, borrowed-record construction,
cloning, borrowed-array return identity, and conditional cleanup/verification.
The repair below addresses their shared retention cause; the focused
integration plan remains the acceptance gate for handoff.
Do not suppress these checks or treat existing native execution evidence as a
substitute for independently verified MIR.

A focused follow-up recognizes owned fields selected through reference formals
when tracing an opaque content entry to its actual storage primitive. It checks
the physical reference/field path and selected callee type, rejects indexing
or additional dereferences, and permits read-only fields under a mutable
formal. The owned aggregate runtime regression passes on LLVM O0 and O3;
`testOwnedStorageReferenceReceiver` passes its direct and projected cases and
forged-path rejection. This is focused evidence only, not resolution of the
remaining integration failures. Nested aggregates containing borrowed
containers remain outside the declared delivery boundary.

The integration run is `run-3469e552844c47dcb39f276d36126e52` (LLVM 23.1.2,
macOS arm64), bound to `537a058de` and snapshot
`03126430c06e7c599c03a1ca4154b952051074f038da8dd2485c4ee224b022f8`.
The follow-up probes used an override object linked against that build; they
are diagnostic evidence and do not constitute a clean-head verification.


### Retention integration repair

The main library's constant-evaluation allocation provider introduced allocation
and release intrinsics into ordinary container and string bodies. The carrier
analysis treated both as unknown retaining calls, poisoning the independently
reconstructed storage effects of their callers and cleanup. The byte provider
allocates fresh raw storage or releases it; neither operation stores a checked
reference/view in a caller-owned slot. Carrier analysis now recognizes those
exact primitive signatures while preserving their allocation, trapping and
memory effects. Ordinary calls with matching shapes and malformed checked
reference inputs do not acquire that contract.

A controlled comparison using the same compiler with the earlier library
passed the four failing owner-replacement, owned-initialization, fixed-array,
and growable-view probes; restoring only the earlier memory-storage provider
also recovered them. With the correction and the current library, targeted
shared-reference-copy, owned-storage, growable-retention, conditional-cleanup
and array-text tests pass. The MIR carrier-flow suite passes its new primitive
classification and negative controls. The entire recorded focused plan must pass on the published corrected head
before integration. PR #425 records the final run, exact head and handoff
status; the earlier failures above are retained as before-fix evidence.


The next integration run (`run-26d05bd23917403685e4eb4cf75f3ea7`, head
`810ea19e`) cleared all 28 ownership assertions and passed 379 of 380 native
borrowed-container cases. It exposed three remaining reconciliation issues:

- Full-library regex helpers select an owned vector through a reference formal
  and stage its method receiver. The content proof must recover that physical
  field path from the exact receiver `CallInput`, checking its call site, role,
  type and borrow mode before independently verifying the callee. Forged paths
  and stages from another call remain rejected.
- `string_view` and C-string values are structurally relocatable even when a
  particular value retains an external owner. The constexpr relocation shortcut
  must exclude text types; their in-owner movement uses the existing tracked
  temporary and owner-aware transfers. Shared-reference records already take
  that tracked route because their structural relocation is unavailable.
- A view used after its owner ends now reports the supported lifetime violation
  `GTI-S2017`, replacing the old unsupported-publication `GTI-S2045` expectation.
  The regression requires the owner-unavailable diagnostic and rejects an ICE.

These corrections do not add a container or lifetime feature. The final PR
validation must cover the corrected native insertion, staged receiver, full
standard-library import, and compile-time container controls together.


### CI consumer regression alignment

The next CI run found stale blanket rejections for
`vector<shared-reference-record>` and borrowed text in arrays and enum payloads.
The owning tests now distinguish valid publication from later invalidation of
its retained owner. Enum payloads use by-value extraction; reference binding
of a payload containing local-owner text remains unsupported. The optional
wrapper's unsupported reference-field shapes retain their rejection tests.

The resource assignment failure was a real admission regression, not an obsolete
expectation: allowing shared-reference record replacement also admitted
replacement of cleanup-bound resource owners. Local-provider probes then failed
cleanup liveness, and a called helper exposed ambiguous stored-owner authority.
Implicit assignment remains unavailable for records whose source destructor
retains borrowed state, and for aggregates containing them. Move construction
remains available. Native controls check provider identity, destruction before
release, no duplicate release, and provider protection after a move. Supporting
replacement of these cleanup-bound carriers requires explicit MIR cleanup-loan
transfer and matching independent verification; this PR does not add that
separate capability.

Optimizer checks cover both raw and owner-aware selected constructors. The
shared effect analysis now includes the selected constructor for both forms,
preserving its allocation, memory, synchronization and escape effects in
instruction and caller summaries. The same construction families now
participate in alias/capture and closed-call range analysis: the destination
address and lifetime-only owner witness are excluded from source constructor
arguments, while passive scalar/record value initialization retains its checked
value facts. Borrowed payloads and transfers that execute user code do not
acquire that passive profile. Existing positive bounds/arithmetic proof counts and negative
alias/invalidation controls remain unchanged; new malformed-owner controls reject
missing witnesses, read-only witnesses, signature mismatches and replacement.
The scalar-fill fixture explicitly states the move-construction requirement of
the storage operation it calls. Runtime initializer checks retain all four
programs at O0/O1/O3 and their output assertions, without requiring obsolete
metadata-only optimization remarks. Missing-target and coherence checks remain.
Text field initialization now has an explicit MIR `Initialize`; tests require its
producer and unique publication to survive optimization and reject removal of
the stage. They no longer demand the obsolete metadata-only text initializer
shape, which independent MIR verification rejects.

`storage_adoption_contract` previously lowered every imported library body and
repeated optimizer/backend admission over that closure for its forged-MIR
controls. It now uses the native driver's reachable-only lowering options.
All source fixtures, unsafe-admission checks, cleanup mutations, O0/O3 emission,
and fixed-address/immovable-element controls remain. The timeout is unchanged;
Linux timing and the five CI-consumer results are recorded on PR #425.


The cleanup runtime consumer also exercises a moved nested guard returned past
a fallible local destructor. Return publication transfers the guard's local
loan into an escaping loan, but carrier flow still named the retired local
loan in the prepared return value. The concrete flow now renames only that
exact moved SSA value's matching, still-valid dependency; independent carried
dependencies and older copies remain unchanged. Independent MIR verification
still checks the publication authority. The existing runtime fixture checks
normal return, failed return cleanup and failure during rollback at O0/O3; a
proof mutation also rejects ending the escaping loan before rollback cleanup.


### Test-runner integration

The legacy test-registration freeze rejected the two new standalone harnesses.
All 391 native cases now live under `tests/{ui,slow}/borrow/retained-storage`, with
separate O0/O3 files preserving 330 accepted-program executions and 452
required rejections. Sources are unchanged. Rejection annotations now specify
the exact diagnostic code, message and source line from the passing baseline,
including warnings; related retained-borrow notes and silent runtime stderr
remain required through explicit runner assertions. The runner's own checks
exercise those assertions in linked and isolated mode, including failures.
All 33 direct carrier-flow test functions now run inside the existing
`mir_borrow_audit` binary. No freeze exception or new legacy registration is
needed. Earlier run names above remain historical evidence.

The first migrated run passed 820 cases and all runner self-tests, but seven
cases exceeded fast CPU budgets: the two borrowed algorithm-composition
variants and five existing library fixtures (regex mutation, deferred asserts,
format, composable I/O and encoding). They retain unchanged bodies and
assertions in `tests/slow`, using its existing per-case budget. The existing
runner gate now walks both source tiers, including the previously unregistered
slow cases, so no case loses CI execution. Fast CPU limits remain unchanged.
