# GTI — Claude Code Guidance

**Read [`AGENTS.md`](AGENTS.md) first.** It is the canonical, agent-neutral
repository guidance, including the owner's standing authorization for
implementation tasks. This file adds only what is specific to Claude Code and
does not restate it. Put durable rules in `AGENTS.md`, not here.

## Orientation

- [`docs/index.md`](docs/index.md) is the documentation map. Read it before
  substantial compiler, language, runtime, build, or LSP work.
- [`docs/architecture/overview.md`](docs/architecture/overview.md) has an
  "Authority By Layer" table near the top. That table is the fastest way to
  decide which layer owns a change.
- [`docs/plans/implementation-sequence.md`](docs/plans/implementation-sequence.md)
  is the single active work queue. Before executable language work, check its
  Ready Queue and the campaign sections at the top of the file; an exclusive
  campaign limits what may proceed. The backend-authority recovery campaign is
  complete, and its permanent rule remains: new executable features extend
  verified MIR rather than adding an AST/HIR-only backend path.
- `AGENTS.md` sections that older Claude guidance did not reflect:
  **Language Direction**, **Feature Proposals And Planning**, **Implementation Task Lifecycle**,
  **Writing Tests** (the only place that says how to write a test),
  **Memory Safety Proofs**,
  **Release Channels And VERSION**,
  **Precompiled Libraries And Build Speed**,
  **General Semantics Before Client Exceptions**, and **Constexpr Evolution**.

## Task Lifecycle

Canonical `origin` is `https://github.com/lang-gti-official/gti.git`, which
also carries toolchain releases. Gitea keeps only the reference website and the
`gti add` package registry; its `main` is frozen. If an
older worktree still names Gitea, follow the current primary checkout's
`AGENTS.md` and workflow skill, and move its task over with `rehost`.

An implementation task ends when its PR is ready and in the merge queue, with
focused validation recorded; the queue merges it and `sync` updates the primary
`main`. This runs through the `agent-workflow` skill and
[`docs/architecture/agent-workflow.md`](docs/architecture/agent-workflow.md).
`main` accepts changes only through the merge queue. Read-only reviews and
audits create no branch or PR, and explicit "PR only", "leave local", or
"review first" instructions override integration. What is specific to Claude
Code:

- Follow [Mac mini storage preference](AGENTS.md#mac-mini-storage-preference).
  Omit `--worktree` in `agent_workflow.py start` to select the SSD or internal
  fallback automatically; build in that task checkout.
- Claude Code's managed worktrees live under `.claude/worktrees/`, inside the
  primary checkout, and `scripts/agent_workflow.py` refuses them. Let its
  `start` command create the task worktree at an absolute path outside the
  primary checkout (the session scratchpad directory works) and do the task
  there. Leave the session's managed worktree clean; the app archives it.
- Task branches use the client's own prefix: `claude/<task>` here,
  `codex/<task>` for Codex. Without `--branch`, the helper picks `claude/` from
  Claude Code's `CLAUDECODE=1`, and it accepts either prefix. The app's own
  session worktree branches are also `claude/…`, but they are not task
  branches.
- The Git stash stack is shared by every worktree and session. Never use a bare
  `git stash` or `git stash pop`.
- Do not run the complete suite to finish a task: post-integration full
  validation runs it on each main head.
  Focused `ctest -R '^name$'` runs and single-file `gti` compiles need no slot.
  Builds and any broad run still go through the shared build window, because
  several sessions share this machine:
  `python3 scripts/build_window.py --kind build -- cmake --build build-release -j 8`.
  The frozen C++ backend has no tests (ADR 031, test-suite redesign); the
  daily slow tier's `slow` label stays out of local broad runs:
  `python3 scripts/build_window.py --kind suite -- ctest --test-dir build-release -j 12 --test-load 12 -LE slow`.
  Check `python3 scripts/build_window.py --status` before starting heavy work.

## Skills

Project skills live in [`.claude/skills/`](.claude/skills). Invoke them with
the Skill tool, or `/<name>`:

| Skill | Use for |
| --- | --- |
| `plan-feature` | new feature designs and draft proposal PRs in `lang-gti-official/rfcs` |
| `agent-workflow` | task branch, checkpoints, PR merge, local-main sync, cleanup |
| `implement-language-feature` | GTI syntax or language semantics |
| `implement-build-feature` | driver, `gti.toml`, projects, packaging |
| `add-diagnostic` | new or revised compiler diagnostics |
| `lsp-synchronization` | `gti_lsp`, editor tooling, Tree-sitter |
| `compiler-architecture-review` | structural or ownership changes |
| `verify-change` | selecting and running proportionate checks |
| `finish-release` | `VERSION` and `Release-Impact` trailer policy for PR delivery |

`AGENTS.md` points agents at [`.codex/skills/`](.codex/skills), which hold the
canonical workflows. Each `.claude/skills/<name>/SKILL.md` ports its Codex
counterpart, because Claude cannot act on Codex's `$skill` invocation syntax or
its `agents/openai.yaml` manifests. The intended differences are invocation
wording, the planner path in `verify-change`, and Claude Code worktree handling
in `agent-workflow`. When a workflow changes in substance, update both copies in
the same change. If they disagree, the Codex copy is canonical: fix the Claude
copy to match it.

## Non-Negotiables

These are the invariants most easily violated by a model working from C++
intuition. `AGENTS.md` and the architecture docs are authoritative.

1. **Source and tests outrank documentation.** When they disagree, resolve the
   disagreement explicitly; do not guess intent.
2. **Never infer GTI semantics from C++ resemblance or from emitted C++.**
   Generated C++ is a representation, never a language definition.
3. **Keep phase authority directional** — syntax in lexer/parser/AST, resolved
   meaning in semantics, concrete instances in HIR, body-local control flow and
   effects in MIR, representation in backends. A later stage must not
   compensate for a fact the earlier stage should have produced.
4. **`docs/plans/` is not evidence of implementation.** Treat a plan milestone
   as unimplemented until source and tests prove otherwise.
5. **Run `git status --short` before starting** and preserve unrelated work.
   The tree often carries in-flight changes.
6. **A language rule is not a library exception.** State it without naming a
   `std::*` type and prove it with an unrelated user-defined type; do not add
   nominal compiler cases for one view, range, callback, or container.
7. **Grow `constexpr` toward MIR execution.** Read the `L-CONST-01` direction
   before extending any constant context, and do not leave two permanent
   execution rules for one operation.

## Working Notes

- Prefer updating an existing canonical document over adding a new one. The
  repository deliberately avoids `v2`, `-final`, and implementation-note files.
- Documentation carries the project's state record; commit messages are terse
  and `git log` is not a reliable guide to direction. Read the owning plan and
  architecture documents instead.
- Build directories (`build/`, `build-release/`, `build-asan/`,
  `build-sanitized/`) are generated. Keep them out of diffs.
