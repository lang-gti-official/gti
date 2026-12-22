# 002: Includes Load Source Units, Not Text

> **2026-10-29 module-only campaign amendment (unreleased):** The owner has
> selected a coordinated hard removal of GTI `#include`, including
> `export #include`, before 1.0. Phase 1 mechanically converts the source corpus
> and rejects the removed syntax; phase 2 establishes production module
> completeness and supplies release acceptance. Neither phase is merged into
> `main` or released until phase 2 completes. The historical include-preservation
> commitments below describe earlier releases and are explicitly superseded by
> this decision for the forthcoming breaking release. Existing released editions
> are not silently reinterpreted.
>
> The prototype uses explicit module interfaces and exports, preserves canonical
> source identity and compiler ownership checks, and resolves `std.name` directly
> to `stdlib/std/name.gti`. Wrapper interfaces and republished legacy includes are
> removed. Useful graph/loading/cache machinery remains shared; recognizing an
> obsolete directive for a targeted error does not accept it. See the
> [two-phase plan](../plans/archive/implementation-sequence.md#module-only-source-campaign-2026-10-29)
> for the obligations recorded at the time. This amendment does not promise that every
> historical include program has a semantics-preserving automatic rewrite.

Status: Accepted

## Context

GTI wants familiar include spelling without C/C++ textual preprocessing,
transitive header leakage, macros, or repeated parsing.

## Decision

`#include "path.gti"`, `#include <std/name>`, and manifest-resolved
`#include <alias/name>` add canonical, load-once source dependency edges. Every
unit is lexed and parsed independently. A unit sees its own declarations,
direct includes, and the implicit prelude. Includes are top-level, cycles are
errors, and only the entry unit may define `main`.

Package aliases are driver input to the same `SourceLoader`, not a second
resolver. They expose only direct declared dependencies; transitive aliases do
not leak. Quoted includes cannot cross package boundaries when a package graph
is active. Direct compilation remains manifest-independent and receives no
package aliases implicitly.

## Alternatives

- Textual inclusion: rejected because it duplicates declarations and imports
  macro/order dependence.
- Immediate named modules: deferred because the current graph already supplies
  identity and direct visibility without inventing an export system.

## Consequences

[ADR 024](024-source-module-interfaces.md) defines an explicit source-module
interface and import/export vocabulary on top of this graph. It preserves the
include contract above; interfaces must be imported rather than included, and
only explicit re-exports add transitive visibility. It does not adopt C++ BMIs
or introduce separate compilation.

Include behavior belongs in `SourceLoader`/`SourceGraph`. A combined program
view of independently parsed units does not imply global visibility. Standard-library paths
resolve only through configured GTI roots, never native C++ include paths.
Package source retains stable provenance for diagnostics/cache identity but
does not gain compiler trust. Workspace and dependency acquisition policy
belongs to `gti_driver`, while include loading and visibility remain compiler
frontend responsibilities.

[ADR 010](010-deterministic-evaluation-and-full-expressions.md) additionally
uses lexical direct-include order to select deterministic program-wide
initialization. Dependency edges therefore retain their directive spans; parse
worklist order and `SourceUnitId` allocation are not substitutes for that
runtime plan. This does not turn includes into textual substitution or
transitive visibility.
