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
mechanism cannot serve before adding another. Distinguish planned capabilities
from what the current importer accepts.

For implementation changes, compare a warm build with a clean build. Show one
edit that preserves work and one that invalidates it. Check diagnostics,
borrow and lifetime decisions, and the work actually skipped.
