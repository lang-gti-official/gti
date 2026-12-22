---
name: plan-feature
description: Plan or design a new GTI language, standard-library, compiler, or tooling feature as a draft RFC and proposal PR in lang-gti-official/rfcs. Use when asked to plan, design, propose, or revise a feature proposal; honor discussion-only, local-only, and no-publication requests. Do not create new RFCs for ordinary bug-fix plans, implementation checklists for accepted designs, or read-only reviews.
---

# Plan A GTI Feature

Follow the [planning contract](../../../docs/architecture/agent-workflow.md#feature-proposals-and-planning).
The owner's standing authorization covers saving a proposal and publishing a
draft PR in [lang-gti-official/rfcs](https://github.com/lang-gti-official/rfcs).
Honor discussion-only, local-only, no-publication or an explicit destination.
The draft's acceptance, implementation and release each require their own
authorization or evidence. Bug-fix plans, execution of an accepted design and
read-only reviews use their ordinary workflow.

- Search existing RFCs and open proposal PRs before drafting. Read GTI's
  [documentation index](../../../docs/index.md), verify current behavior in source and
  tests, and link decisions or historical records that explain the design.
- Follow the RFC checkout's instructions, generator and template. Use a
  dedicated client-prefixed branch and preserve an existing RFC's identity
  and history when revising it.
- Describe the complete user outcome, proposed rules, examples, alternatives,
  compatibility, costs, safety invariants, prerequisites and acceptance
  evidence. Let technical dependencies determine the delivery approach.
  Flag open design decisions and keep a new proposal in draft status.
- Regenerate the catalog and run the RFC checks. Publish the draft PR under
  the authorized scope, link the proposal back to it, and report both links
  and open questions. Follow the RFC repository's decision process for changes
  to an accepted design.
