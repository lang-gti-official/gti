# ADR 031: Native LLVM Backend Foundation

Status: Accepted

LLVM is now the shipped default on all supported targets and the only backend
under development. The [C++ backend separation](#c-backend-separation-2026-11-10)
supersedes the earlier default, comparison and migration instructions below.

## Context

When this foundation was introduced, GTI's production compiler lowered the
language through the C++ backend, but its meaning was already independent of
C++. ADR 016 completed the
prerequisite for another backend: every executable backend receives one sealed,
verified `LoweredProgram` after MIR optimization and cannot consult AST,
semantics, HIR, source MIR, optimizer-private state, or generated C++.

ADR 006 adopted a narrow set of LLVM support libraries before that contract was
complete and deliberately excluded LLVM code generation. That exclusion served
its original scope; it is revised here rather than treated as a permanent ban.

## Decision

GTI has two independent executable-backend implementations behind the existing
`Backend` interface:

```text
                                      -> CppBackend -> C++ source
verified optimized MIR -> LoweredProgram
                                      -> LlvmBackend -> native object
```

`CppBackend` remains the default on every target except macOS arm64 and Linux
x86_64 during the transition ([macOS arm64](#default-backend-on-macos-arm64-2026-10-27)
and [Linux x86_64](#default-backend-on-linux-x86_64-2026-10-29) promotions),
and it is not the primary development backend under the policy below. `LlvmBackend` is an installed,
selectable backend which verifies the same `LoweredProgram` and checks native
admission before initializing the host LLVM target. O-LLVM-04/05/06 admit the
documented scalar, places/text and ordinary class/lifecycle profiles; other valid programs report the classified
`GTI-B0003` limitation. It does not manufacture a program merely to prove that
LLVM can emit one.

The following boundaries are mandatory:

- `LlvmBackend` consumes only `LoweredProgram` plus explicit backend policy.
  It does not include or link frontend construction APIs, receive source MIR,
  parse generated C++, invoke `CppBackend`, or reuse C++ representation plans,
  emitters, names, or helpers.
- LLVM headers and LLVM types remain private to the backend implementation.
  The public `llvm_backend.h` interface contains only GTI-owned enums and
  values. Installed headers remain parsable without an LLVM include path.
- Backend-neutral missing facts are added to and verified in `LoweredProgram`.
  LLVM-specific types, data structures, calling-convention objects, or target
  machines never become cross-phase authority.
- `gti_llvm_backend` is a distinct compiled and installed library depending on
  `gti_compiler`. It privately owns LLVM `Core`, `nativecodegen` and `Passes`
  component roots. The compiler core retains ADR 006's support-only link surface.
- System builds resolve those component roots from the selected LLVM package.
  Bundled builds build only the host target and install the exact static target
  closure recorded by CMake. The link-surface gate permits that closure only on
  commands which link `gti_llvm_backend`.
- Native target and assembly-printer initialization is shared inside the
  backend and idempotent. Application code generation requires the lowered
  contract and host-target checks. The separate
  [procedural profile](../architecture/backend.md#procedural-host-libraries)
  emits verified staged MIR for the build host as an object, which the driver
  links and runs in a worker process. The backend holds no JIT. The OrcJIT
  engine added on 2026-12-15 was removed on 2026-12-23.
- `BackendArtifactKind::Object` hands off an ordered list of relocatable
  objects. The driver owns atomic publication, caches, runtime and native
  inputs, and passes the list to `NativeLinkRequest` in order. Compiled-scalar
  and embedding libraries require exactly one object. This extends the original
  single-object handoff for [RFC 0006](https://github.com/lang-gti-official/rfcs/pull/7)
  while preserving file names and link arguments for single-object builds.
- `CompilationRequest` owns executable-backend selection. `cpp` remains the
  default; direct CLI compilation exposes `--backend cpp|llvm`. Explicit C++
  representation options are rejected with `llvm` rather than being silently
  ignored. Inspection backends retain their dedicated entry points.

The LLVM backend initially accepts only the configured host target. Cross
target initialization and target-machine policy are separate work because they
must follow GTI's selected `TargetInfo`/`TargetDataLayout`, not LLVM host
defaults.

## Production Direction (2026-10-24)

LLVM is the intended public production backend, not merely an optional
experiment contingent on a C++ performance regression. This revises the earlier
roadmap's non-requirement without changing the current production default.
The transition must preserve the complete current language and its safety,
failure, lifetime and execution-cost contracts on macOS and Linux.

The [archived LLVM campaign](../plans/archive/implementation-sequence.md#llvm-production-backend-campaign)
recorded how coverage, admission and native layout, ABI and runtime decisions
informed executable lowering. Its assignments and milestones are historical.
The [readiness audit](../architecture/archive/engineering-history.md#llvm-readiness-audit-2026-10-24)
records the foundation's strengths and the remaining architectural obligations.

GTI's internal native ABI and object layout belong to LLVM representation, while
the selected language target, concrete declarations, effects, initialization,
cleanup and failure semantics remain sealed upstream facts. Native C calls need
target ABI classification in addition to record offsets. Host/runtime operations
need explicit ABI bindings; generated C++ templates and C++ exception transport
are not a native backend contract. These boundaries must be settled centrally,
not independently rediscovered by each language-family emitter.

## Backend Development Policy (2026-10-25)

The owner explicitly deprecates C++ **as the primary backend**. LLVM is the
primary development and intended production backend. The project does not have
the development budget to implement both in parallel, so until v1.0:

- New backend capabilities, feature work and optimization target LLVM. There
  is no C++ feature-parity or catch-up requirement for new language work.
- C++ receives bug fixes only, preserving existing supported behavior and its
  usefulness as a comparison oracle. This includes repairs needed when shared
  compiler interfaces change, not new feature development disguised as repair.
- Existing correct comparator cases and regression evidence remain valuable.
  C++ does not define GTI semantics and is not an oracle for a shape it cannot
  correctly represent. Such gaps need explicit records and independent
  semantic/MIR-based expectations, native execution, cleanup/failure and target
  evidence. Neither copying a comparator bug nor suppressing a known regression
  establishes correctness.

After v1.0 the owner may explicitly reconsider bringing C++ up to LLVM's
supported surface. This is neither backend removal nor a promise of parity,
and reaching v1.0 does not automatically resume C++ feature development.

Development priority and the shipped default are separate. This policy changes
neither backend selection nor diagnostics: `cpp` remains the current default
until O-LLVM-16's coverage, safety, runtime-cost and installed-toolchain gates
pass. LLVM still rejects unsupported required operations before publication;
there is no hidden C++ fallback. A later default switch is an implemented,
validated delivery change, not something this policy declares complete. The
owner has since made that switch for macOS arm64 alone; see
[below](#default-backend-on-macos-arm64-2026-10-27).

The LLVM campaign must cover its frozen language baseline and reconcile new
main features even when they have no C++ implementation. Keep backend support
explicit in tests and documentation. C++ parity is not an extra promotion gate,
and its absence does not waive any LLVM execution, rejection, cleanup,
sanitizer, ABI/platform or performance obligation.

## Shared Implementation Contracts (2026-10-25)

The campaign's [LLVM-C01 through LLVM-C09](../plans/archive/implementation-sequence.md#shared-cross-milestone-contracts)
were individually reviewed and approved, with refinements reconciled against
`481b3d7155d116dc7f6de7770302807cd7291fee`. They establish cross-family authority,
representation, publication, adapter, boundary, admission and cost obligations.
They are not claims that pending families execute or a public stable binary ABI.
**C04's final failure transport remains open:** approval covers one ABI authority
and the evaluation direction below, not a selection of native unwinding or
permanent status returns. This supersedes the initial requirement to normalize
future erased calls to status/result/failure channels.

Each emission unit owns isolated mutable session state; immutable verified
input may feed independent sessions. Backend analyses may derive optimization
facts but must not recreate source semantic authority. This leaves parallel
emission and optimization possible without cross-generation mutable registries.

In particular, storage layout, a body's value form and ABI transport are
distinct: the current `addressOnly` transport flag does not mean every such
body operand is an address. Layout, value operations and ABI planning cooperate
without becoming one all-purpose layout object. Destination initialization and
drop ownership follow MIR publication events, not mandatory universal runtime
flags or temporary copies. Register transport and scalar replacement remain
possible where identity and lifecycle permit them. All definitions and call
forms share the private ABI planner; native C classification stays separate.

The implemented backend uses status propagation. The
[C04 evaluation](../plans/archive/implementation-sequence.md#c04-failure-transport-evaluation)
must compare it with native unwinding, the leading alternative for hosted GTI,
before dynamic-call and worker conventions entrench that transport. Compare
successful-path runtime and code size, exact cleanup/nested failure/worker
containment, record ownership and source provenance, FFI contracts, runtime
dependencies and supported targets. MIR success/failure edges can drive either
mechanism; they do not dictate status-returning machine functions. Source
`expected` remains an ordinary value protocol. Abort skips stack cleanup and is
not equivalent evidence or an approved new profile. Record the decision and
validate its implementation before changing the transport.

Erased invocation uses a planned conceptual code/environment boundary, not
mandatory two-pointer public layout or heap allocation. Effects, ownership and
caller attribution must be verified before erasure; physical failure transport
depends on C04. Adapters are mechanical glue, not implicit conversions or casts
that conceal incompatible signatures. Direct calls remain eligible for their
cheaper ABI, inlining and devirtualization.

Safe payloads initially use explicit tags and aligned storage; native unions
gain no automatic tag. All consumers query replaceable representation plans,
so a later proven niche encoding need not change lifetime semantics. Host/
foreign services have explicit ABIs, normally C where required; generated GTI
helpers retain GTI ABI and LLVM-direct operations need no runtime call. Unwind
permission is per boundary: non-unwinding C interfaces contain failure, while
GTI-native unwinding, if selected, is not a blanket license for foreign C++
exceptions. Thread attachment/ownership and atomic access obey GTI's contracts.

Admission follows the proven required closure, including indirect, cleanup,
initialization and worker dependencies. Dormant unsupported definitions should
not reject programs merely by inclusion; uncertain roots remain conservative.
There is no silent C++ fallback. Representation changes invalidate affected
artifacts; debug locations and LLVM attributes require truthful plans/proofs.
Sound optimization is encouraged, and equivalent-contract runtime evidence,
not correctness alone, determines performance acceptance.

Failure transport, exact byte layouts and target C aggregate classifications
remain decisions requiring the named ownership, execution and cost evidence.
Changes to these contracts require a recorded rationale and affected-consumer validation;
there is no requirement to preserve an experimental private binary ABI.

## Default Backend On macOS arm64 (2026-10-27)

The owner promoted LLVM to the default executable backend for the macOS arm64
target. Other targets keep C++ as their default and follow later, each on its
own evidence. This narrows O-LLVM-16 rather than closing it: its Linux and
remaining-target gates stay open. The evidence is recorded in the
[O-LLVM-16 candidate status](../plans/archive/implementation-sequence.md#o-llvm-16-complete-coverage-and-production-promotion).

- `defaultBackend(TargetInfo)` owns the choice: LLVM when the resolved target is
  macOS arm64, C++ otherwise.
- An explicit choice wins: `--backend`, then a project profile's `backend`.
  Without one, the C++-only options `--std`, `--keep-cpp` and a profile's
  `keep-cpp` select C++ instead of being rejected, because they configure only
  that backend. Combined with an explicit LLVM selection they are still
  rejected.
- There is no fallback. A shape LLVM does not support reports `GTI-B0003`, and
  `--backend cpp` or a profile's `backend = "cpp"` selects C++.
- The project cache stores C++ and object artifacts under separate schemas, so
  no cached build is restored for the other backend and no cache or project
  migration is needed.
- C++ stays selectable on every target and bug-fix-only, as above.


## Default Backend On Linux x86_64 (2026-10-29)

The owner extended the LLVM default to Linux x86_64. `defaultBackend(TargetInfo)`
now selects LLVM for macOS arm64 and Linux x86_64 and C++ for every other
target, including Linux arm64, which has no promotion evidence yet. The
selection rules above are otherwise unchanged. The evidence, recorded in the
[O-LLVM-16 candidate status](../plans/archive/implementation-sequence.md#o-llvm-16-complete-coverage-and-production-promotion):

- The full suite on an Ubuntu x86_64 runner (system LLVM 21, GCC 14 build)
  with LLVM as the default matches the C++-default run apart from a stub
  cross-toolchain test that now pins `--backend cpp`; neither run shows LLVM
  wrong code or an LLVM refusal.
- A both-backend sweep of every single-file program found that every program
  the C++ backend compiles behaves identically on LLVM, apart from the recorded
  base-destructor dispatch divergence in which C++ is wrong.
- The release configuration's bundled LLVM 20.1.0 builds and links the backend
  without source changes; bundled builds now also build the `clang` and `opt`
  test tools so the same LLVM evidence runs against the pinned release LLVM.

Linux failures common to both defaults are recorded rather than attributed to
LLVM: three C++-backend cases under GCC, three LSP harness timeouts and
host-speed timeouts on the shared runners.

## C++ Backend Separation (2026-11-10)

The owner separated the frozen C++ backend from default builds, tests, CI and
releases. Maintaining it as a comparison oracle had pulled its limitations into
unrelated work: about ninety general test files asserted language behaviour
through generated C++ text, so an LLVM-only feature that the C++ backend
correctly refused broke tests that had nothing to do with C++. The weekly lane
had never passed. This supersedes the bug-fix and comparison-oracle commitments
of the [backend development policy](#backend-development-policy-2026-10-25) and
the per-target defaults of the two promotions above.

- LLVM is the default backend on every target. `defaultBackend(TargetInfo)`
  always returns LLVM; a target the LLVM backend does not support reports that
  error instead of falling back to C++.
- The C++ backend's code stays in the tree, frozen, behind the CMake option
  `GTI_ENABLE_CPP_BACKEND` (off by default). Default builds, CI, nightlies,
  betas and stable releases neither build nor install it.
- In a toolchain without it, explicitly selecting C++ (`--backend cpp`,
  `--std`, `--keep-cpp`, `--emit-cpp`, or a profile's `backend = "cpp"` or
  `keep-cpp`) is a configuration error: `GTI-B1005` at the profile for project
  builds, a usage error for direct invocations. There is no silent fallback.
- No general test may build or run the C++ backend. Tests assert language
  behaviour through backend-neutral oracles: diagnostics, semantic facts, MIR,
  and LLVM execution. The C++-only entries (`cpp_mir_*`, `cpp_debug_artifacts`)
  and the hand-dispatched `cpp-backend.yml` were deleted on 2026-11-16 (owner
  decision: the backend "is deprecated and has no active development"; see the
  [test-suite redesign](../plans/archive/test-suite-redesign.md)). The backend-neutral
  `lowered_program_corpus_census` moved to the daily slow tier.
- Shared compiler changes carry no obligation to keep the C++ backend
  compiling or passing. Accept that it will drift from MIR: reintroducing it is
  a future owner decision and a port, not a toggle.

Cross-backend comparison is no longer part of validation. LLVM O0 and O3 must
still agree on every shipped example (`mir_cutover_corpus_oracle`, in the daily
slow tier since 2026-11-16), alongside native execution, sanitizer and
installed-toolchain evidence.

## Current Status

The foundation and O-LLVM-02/03 establish build, package, driver, CLI,
initialization, artifact, diagnostic, coverage/admission and dependency
boundaries. Admission over an owning verified snapshot inventories the complete
current vocabulary and represented shapes, then rejects pending requirements
before LLVM initialization. The private session now plans target layout,
declarations and signatures and verifies/emits objects for infrastructure
oracles. O-LLVM-04 adds direct scalar/control-flow execution and defined-failure
channels. Selecting `--backend llvm` emits a native object for its admitted host
profile; unsupported required operations fail with `GTI-B0003` without replacing
an existing output artifact. O-LLVM-05/06 add selected references, fixed arrays,
counted text, concrete non-polymorphic classes, deterministic cleanup and TLS.
Private ownership capabilities, payloads, polymorphism, general native calls,
worker/callback execution and full library conformance retain later milestones.

O-LLVM-02/03 implement coverage/admission, module ownership, bounded symbol/ABI
mapping, target-machine construction, LLVM verification and object machinery. O-LLVM-04
lowers scalar functions, arithmetic and control flow, including checked
failure paths rather than only successful execution. Unsupported required
`LoweredProgram` operations remain classified rejections; mixed per-function
C++/LLVM emission and a cross-backend private ABI are not permitted. Default
promotion on targets other than macOS arm64 still waits for the campaign's
complete conformance gate.

## Consequences

- A native backend can now be implemented without redesigning backend
  selection, public headers, CMake target ownership, host initialization,
  object linking, or the `LoweredProgram` consumer boundary.
- Self-contained toolchains grow by the exact native LLVM static component
  closure for their host architecture. That cost is isolated to the backend
  target and release package rather than broadening `gti_compiler`.
- Merely selecting LLVM never changes GTI semantics. LLVM is the default on
  macOS arm64 and Linux x86_64; C++ remains the transitional default elsewhere, with a
  bug-fix-only support policy rather than a promise of complete future language
  coverage. LLVM rejects a shape it does not support rather than miscompiling
  it.
- Boundary tests reject frontend and C++ representation dependencies, forged
  lowered programs are rejected before LLVM initialization, and driver and CLI
  tests pin each target's default and the explicit limitation diagnostic.
