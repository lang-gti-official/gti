---
name: compiler-performance-engineering
description: Diagnose or improve GTI compiler, build, and language-server performance. Use for latency or memory regressions, profiling hotspots, scaling failures, optimization of generated LLVM code, and performance comparisons that require representative workloads and baseline evidence.
---

# GTI Compiler Performance Engineering

Define the operation that matters to the user and its observed cost. Separate clean
compilation, unchanged builds, and edited rebuilds. For editor work, measure the
corresponding interaction over JSON-RPC, such as open to diagnostics or edit to a
current completion result. For generated code, select representative inputs and
check the resulting program's behavior. Include a relevant project or workload and
vary the input dimension suspected of driving cost, such as dependency fanout,
generic instantiations, or edit frequency.

Use [GTI benchmarks](../../../benchmarks/README.md) for existing workload recipes.
`scripts/compile_time_compare.py` compares optimized host compilers through verified
MIR and through full direct LLVM builds. Direct builds omit the project cache, so
use the actual project workflow for rebuild measurements. `scripts/lsp_benchmark.py`
captures interaction samples and frontend work traces. Its smoke mode checks
measurement and work invariants. The benchmark guide also links the
generated-program runners. For an intermittent completion failure, replay partial
member names and count missing, stale and cancelled replies separately. A low median
among successful replies can conceal a near-unusable editor.

Attribute costs with phase timings or stack profiles and use targeted counters to
explain the work. Look for repeated traversal or materialization, expensive queries
and allocation, excessive invalidation, retained state, serialization, or scheduling
and link costs. Check whether the proposed change removes work, lowers its cost, or
shifts it elsewhere. Prioritize opportunities with a meaningful total cost or
scaling impact. Isolated measurements can explain a mechanism. If a pass runs twice
as fast but consumes only 1% of the build, even that win saves about 0.5% overall
with other costs unchanged. For a broad speedup request, follow the remaining
critical path and address the dominant costs within scope.

Compare exact baseline and candidate revisions with matching optimized toolchains,
inputs, settings, and cache state. Control or record competing load and collect
intrusive profiles separately. Interleave repeated samples where supported and
retain raw results, provenance and commands. Report absolute and relative changes
with variability, and examine tail latency, peak or retained memory, and scaling
where material. Validate equivalent observable behavior and affected invariants
across the cases that could make the fast path unsound. Keep deterministic
correctness and work assertions separate from noisy timing evidence.

For cache design, consult [incremental
compilation](../incremental-compilation/SKILL.md). A profiling request authorizes
investigation. Apply changes when implementation is in scope.
