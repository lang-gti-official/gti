# GTI Documentation Map

GTI is an independent systems language with C++-familiar syntax, explicit
ownership, and deterministic cleanup. Its independent language semantics guide
the shipped LLVM backend. Use source and tests to resolve any disagreement
about the current implementation.

[GitHub](https://github.com/lang-gti-official/gti) hosts the compiler source,
issues, pull requests, CI, and toolchain releases. Gitea hosts the standalone
reference site and the `gti add` package registry. Use the
[Gitea issue map](plans/archive/gitea-issue-map.md) to translate issue numbers
from before 2026-10-29.

## Language

Start with the [language index](language/index.md) for the scope, source
grammar, static and execution semantics, and individual feature and library
contracts.

## Compiler Architecture

- [Compiler overview](architecture/overview.md) covers the pipeline and phase boundaries.
- [Frontend](architecture/frontend.md), [semantic analysis](architecture/semantic-analysis.md),
  [HIR](architecture/hir.md), and [MIR](architecture/mir.md) cover their respective phases.
- [Borrow checker with lifetimes](architecture/borrow-checker.md) covers the
  checker of RFC 0021, who answers for what, and which parts are temporary.
- [Draft RFC 0016 amendment](architecture/rfc-0016-procedural-macros.md)
  covers verified procedural macro programs and their invocation inputs.
- [Optimization](architecture/optimization.md) and [backend](architecture/backend.md)
  cover MIR optimization and native LLVM lowering.
- [Standard library and runtime](architecture/standard-library-and-runtime.md)
  covers the boundary between source policy, compiler facts, and native services.
- [Four reuse systems](architecture/build-and-driver.md#four-reuse-systems) explains
  library artifacts, metadata, incremental compilation and build freshness.
- [Build and driver](architecture/build-and-driver.md), [LSP](architecture/lsp.md),
  [formatting](architecture/formatting.md), [diagnostics](architecture/diagnostics.md),
  and [reference documentation](architecture/reference-documentation.md) cover tooling.
- [Verification](architecture/verification.md) covers how to validate compiler and
  tooling changes. [Writing Tests](../AGENTS.md#writing-tests) covers test placement
  and expectations.

## Feature Proposals

The [GTI RFC repository](https://github.com/lang-gti-official/rfcs) hosts feature
proposals and design decisions. Use the
[planning workflow](architecture/agent-workflow.md#feature-proposals-and-planning)
for proposing new features and [GitHub issues](https://github.com/lang-gti-official/gti/issues)
for tracked work. Use the language and architecture documents to establish
implemented behavior.

## Decisions

[Architecture decision records](decisions/) preserve the rationale for
significant decisions. [ADR 012](decisions/012-outcome-first-systems-readiness.md)
records GTI's systems-language direction and performance requirements.

## Historical Records

Use the relevant sections of current architecture documents for engineering
decisions. Historical commands, measurements and earlier limitations describe
the revision under review. Check current code and tests before relying on them.

- [Verification records](architecture/archive/verification.md) preserve prior
  validation runs and feature evidence.
- [Engineering history](architecture/archive/engineering-history.md) collects
  earlier designs, backend audits and benchmark results.
- [Frozen C++ backend](architecture/archive/cpp-backend.md) records the retired
  emitter's implementation.

- [Plan archive](plans/archive/README.md) contains historical plans, sequences,
  roadmaps, and delivery records.
- [Historical third-party audits](https://github.com/lang-gti-official/gti/blob/a7a05988f55092ad632b40cadb3898778c8a9eff/docs/third-party-audit/README.md) preserve evidence
  from 2026-08-22.

## Maintenance

Use the [agent workflow](architecture/agent-workflow.md) for implementation and
integration. Update the owning architecture or language document and its tests
when behavior changes. Record significant rationale in a decision record and
link its RFC where relevant.
