# GTI Claude Code Guidance

Read [AGENTS.md](AGENTS.md) first for the repository's engineering mandate,
validation rules, and standing authorization.

- Invoke repository skills from [`.claude/skills/`](.claude/skills) with the
  Skill tool or `/<name>`. Keep their substantive instructions aligned with
  the canonical [Codex skills](.codex/skills) when editing a workflow.
- Let `scripts/agent_workflow.py start` create the external task worktree.
  Claude Code's managed session worktrees under `.claude/worktrees/` are
  unsuitable for the helper. Leave the managed checkout clean for the app to
  archive. Follow the [storage guidance](AGENTS.md#mac-mini-storage-preference).
- The helper defaults to `claude/<task>` for `CLAUDECODE=1`. Use the task
  branch created by the helper. The app also uses the `claude/` prefix for
  session worktrees.
- The stash stack is shared across worktrees and sessions. Never use bare
  `git stash` and `git stash pop`.
