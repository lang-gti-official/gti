---
name: finish-release
description: Apply GTI version and release policy to focused-validated work delivered through the agent-workflow merge-queue lifecycle. Use when an implementation is ready to deliver or the user asks to commit, publish or release. Asynchronous release publication does not block completion.
---

# Finish A GTI Release

Use [agent-workflow](../agent-workflow/SKILL.md) to deliver validated work.
Follow the [published toolchain contract](../../../docs/architecture/build-and-driver.md#published-toolchain-channels)
and [GitHub release train](../../../docs/architecture/build-and-driver.md#github-release-train)
for publication and backports.

- A shipped behavior or packaging change adds one user-facing
  [changelog fragment](../../../changes/README.md). For shipped-file edits
  with internal impact, use an internal fragment or the required
  `Release-Impact: internal` and nonempty `Release-Reason:` trailers.
  Documentation and agent automation require neither. Release cuts own
  `VERSION` and `CHANGELOG.md`. Recheck release impact when conflict
  resolution changes shipped files.
- For a shipped stdlib source change, update its
  [surface census](../../../docs/architecture/standard-library-and-runtime.md#executable-surface-census)
  entry, or use `Stdlib-Surface: unchanged` and a nonempty
  `Stdlib-Surface-Reason:` trailer when the classified surface is unchanged.
- Include the applicable checks in [verification](../verify-change/SKILL.md).
  Run `python3 scripts/check_release_version.py origin/main HEAD` and
  `python3 scripts/check_stdlib_surface_review.py origin/main HEAD`.
- Merge queue, integration artifacts and the release train gate production
  publication. Leave publication to their workflows. Follow the owner's
  request for a release cut, beta backport, rollback or installation, using
  the documented workflow. Report the validated handoff and resulting
  integration status under the implementation contract.
