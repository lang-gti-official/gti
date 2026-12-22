---
name: implement-build-feature
description: Implement or modify GTI direct compilation, gti_driver, gti.toml manifests, project commands, targets, profiles, native linking, artifact publication, path safety, caching, workspaces, dependencies, lockfiles, package resolution, build diagnostics, or LSP project configuration. Use for build-system and package-orchestration work rather than source-language semantics.
---

# Implement A GTI Build Feature

Locate the relevant sections of [build and driver architecture](../../../docs/architecture/build-and-driver.md)
and trace current CLI, driver, frontend and relevant tooling behavior. Apply
[agent-workflow](../agent-workflow/SKILL.md), or use
[plan-feature](../plan-feature/SKILL.md) for a design-only request.

- Establish direct-mode compatibility and the requested project behavior.
  Keep argument interpretation and presentation in the CLI, project and
  artifact orchestration in the driver, and language semantics in the compiler.
  Resolve configuration before frontend entry and reuse its compilation
  request path. Give LSP a read-only project view with document overlays.
- Preserve exact argument vectors, target propagation, deterministic ordering,
  path containment, symlink safety and atomic publication. Consider failure,
  retries and partial artifacts at the operation's real entry points. Implement
  missing dependencies of the outcome in the owning layer.
- Before choosing scope, exercise the affected command on a representative
  project. For incremental or cache behavior, compare the initial build, an
  unchanged rebuild, and a typical edit. Check outputs and measure work
  avoided, such as compilation or linking, along with elapsed time where
  it matters. Trace cache misses and other common fallbacks, and fix in-scope
  cases that repeat unnecessary work or leave the project workflow incomplete.
- Use project transcripts for observable CLI and manifest behavior and unit
  tests for pure model logic. Cover precedence, invalid inputs, native failure
  and installed resource discovery as applicable. Follow
  [Writing Tests](../../../AGENTS.md#writing-tests).
- Update current architecture and apply [release policy](../finish-release/SKILL.md).
  Use [implement-language-feature](../implement-language-feature/SKILL.md)
  when source meaning or compiler/runtime contracts change.
