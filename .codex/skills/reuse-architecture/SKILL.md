---
name: reuse-architecture
description: Classify GTI compiler and build reuse when designing or reviewing .gtilib, .gtimeta, incremental records, or build caches. Use to identify overlap before adding storage or invalidation rules.
---

# GTI reuse architecture

Read the [four systems and rules](../../../docs/architecture/build-and-driver.md#four-reuse-systems).
Name the work to skip and who consumes the result.

- Import and link a dependency → separate compilation.
- Check against its metadata alone → metadata-only compilation.
- Keep unaffected work after an edit → [incremental compilation](../incremental-compilation/SKILL.md).
- Decide whether to rebuild, restore or relink a target → build orchestration.

Trace the existing writer, reader and validity check. If a change spans systems,
name the fact passed between them and its owner. Explain why an existing
mechanism cannot serve before adding another.

When a planned capability is needed, implement it in the owning system.
For example, if the LSP needs standalone dependency metadata, implement
`.gtimeta` using the shared `.gtilib` metadata schema. Avoid a separate LSP
format. Verify what the importer can consume before claiming support.

For implementation changes, compare a warm build with a clean build. Show one
edit that preserves work and one that invalidates it. Check diagnostics,
borrow and lifetime decisions, and the work actually skipped.
