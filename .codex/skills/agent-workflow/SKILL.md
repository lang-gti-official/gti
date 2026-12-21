---
name: agent-workflow
description: Carry GTI implementation tasks through isolated branches, published checkpoints, focused validation, GitHub merge-queue integration, local-main synchronization, and safe worktree cleanup. Use for repository changes and resuming unfinished implementation tasks; read-only discussions and audits do not create branches or PRs.
---

# GTI Agent Workflow

Use [AGENTS.md](../../../AGENTS.md) and the [implementation contract](../../../docs/architecture/agent-workflow.md)
as the authority for publication, validation, integration and cleanup. Before
substantial work, use the [documentation index](../../../docs/index.md) and
document headings to locate the applicable ownership sections. Route new feature proposals through
[plan-feature](../plan-feature/SKILL.md).

- Inspect status, preserve other work and follow the [chat title contract](../../../docs/architecture/agent-workflow.md#sidebar-task-titles).
  Treat the user's requested outcome as the task boundary. Determine the scope,
  implementation approach and necessary prerequisites from live code and
  accepted decisions. Checkpoints can divide review and validation without
  narrowing completion.
- Use [the lifecycle helper](../../../docs/architecture/agent-workflow.md#task-identity-and-operations) from
  canonical GitHub `origin/main`. Use `start` to publish the isolated branch
  and apply the [storage preference](../../../docs/architecture/agent-workflow.md#storage-selection). Use
  `checkpoint` for meaningful commits and the draft PR. Publish progress before
  pauses or handoffs. Honor explicit publication and integration limits.
- Use [verify-change](../verify-change/SKILL.md) to select evidence and record
  it through the helper. Follow [risk-based validation](../../../docs/architecture/agent-workflow.md#risk-based-batch-validation)
  and apply [release policy](../finish-release/SKILL.md). Integrate through the
  required PR checks and merge queue.
- Use `finish` for the validated handoff. A recorded rollup, awaiting-CI or
  queued state completes the contributor handoff under the normal workflow.
  Follow [integration and validation](../../../docs/architecture/agent-workflow.md#integration-and-validation)
  for failed checks, conflicts, renewed validation and explicit monitoring.
- Use `sync` after confirmed integration. Follow [preservation and cleanup](../../../docs/architecture/agent-workflow.md#preservation-and-cleanup)
  to protect local main, unique commits and residual work. Retain exact commands,
  evidence and live handles according to the [execution contract](../../../docs/architecture/agent-workflow.md#bounded-output-analysis-and-waiting).
