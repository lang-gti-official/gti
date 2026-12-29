# Draft amendment to RFC 0016 on prepared procedural macros

This is proposed text for [accepted RFC 0016](https://github.com/lang-gti-official/rfcs/pull/17).
The amendment is under review with the implementation. It changes no GTI
syntax, lookup rule, evaluation order, diagnostic or execution limit.

## Semantic rules

Replace the exclusion of macro-defining units **for producer preparation**
with the following exception. A procedural macro definition can provide a
reusable, verified program even when its unit is ineligible for an
application body record. This grants no eligibility to any application
body. The rules for constructors, lambdas, infallible functions, audit
builds and optimizing application partitions are unchanged.

Separate three operations.

1. Prepare one complete executable program per valid definition,
   specialization and compilation context. Include every reachable body and
   signature, all control and cleanup paths, failure metadata and source
   origins. A nested constant used while preparing the program is an input.
2. Invoke the program with the present syntax, host services and remaining
   budgets. Charge preparation and execution according to the existing
   evaluation rules, even on a hit. Reproduce warnings and report errors
   at their current sites.
3. Reuse an expansion only when its own inputs still match, including
   invocation syntax, hygiene, observations and locations. A new argument
   can require execution without requiring preparation.

## Stable identities and dependencies

Locate the producer by compiler, definition owner and declaration,
ordered type and value arguments, target and layout, limits, execution
engine and validation modes. A session ordinal, traversal position, set
of completed bodies or presence of application body records cannot
identify a specialization.

A locator is a way to find a candidate. Validate the candidate against
the current definition's complete lookup environment. Include active
source and directives, imports and reexports, implementation partners,
the prelude, package identities and checked inputs, embedded bytes,
earlier expansions, and host observations. Preserve negative answers.
For example, adding a better match or making a previously false
`requires` expression true invalidates the old program even if every
previously selected callee is unchanged. Preserve the complete visibility
domain, including declaration order. Omit an unrelated macro body only
when the compiler proves it unreachable and can rebind all affected
source locations. Preserve the signature in that case.

A restored unit owns its internal numbering. Every reference crossing
into a live analysis must resolve uniquely and satisfy its original
contract. Request a deferred body by the normal body-demand mechanism.
A proof cannot finish a definition, turn a declaration into an
executable body or override a failed proof. Missing evidence, ambiguous
rebinding, changed dependencies, invalid authentication, insufficient
budget and an incomplete analysis all require ordinary checking. A nested
invocation contributes its observed work and depth to the enclosing
preparation. Each new invocation retains its own execution limits.

## Records, diagnostics and tooling

Resolve the open question about syntax-inspecting macros by keeping the
prepared program with the existing staged-program caches. This is a
narrow exception to the proposal's avoidance of serialized IR. No
application HIR or MIR is added to the incremental body records.
Authenticate persistent program records and their verification effects
under the existing compiler and cache trust domains. Project-derived
evidence stays within the project cache lifetime. A package cannot
supply proof authority. An editor can retain its own verified facts in
memory under the same checks. Unsaved source must stay private.

Check clean, edited and editor consumers against ordinary evaluation.
For accepted edits compare body output, diagnostics and program
inventory. For rejected edits compare the complete diagnostics, including
locations and expansion notes, with reuse disabled. Count producer
preparations, invocations and expansion reuse independently of constant
and application work. The acceptance criterion is one preparation per
distinct program in a build and zero on later unrelated caller edits.

See [the implementation contract](semantic-analysis.md#reusing-a-verified-producer)
for the dependency evidence, cache domains and publication rules.
