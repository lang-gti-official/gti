# Declaration generation costs

Run `python3 benchmarks/declarations/measure.py build/gti --rounds 3` on
macOS using an optimized host compiler. It prints one JSON record per
variant and repetition. Each pair uses separate project directories and
alternates order. The two programs call the same public sensor function
and must print 19. The control writes the local function by hand.

Each run measures the first target build, a repeated build after tracked
inputs are known, an excluded driver body edit, and an argument added to
both signature and call. A fresh target directory does not clear global
compiler caches. The script reports elapsed wall time, macOS time(1)
peak resident size, executable size and the driver's cache result.
`generation_us` measures frontend selection and generation, excluding
driver interface collection. The nested `invoke_us` includes the isolated
procedural invocation. Timings from a cache hit can be zero.

The last build links the existing allocation test provider and counts
GTI allocator requests during one call to the edited sensor function.
The uninstrumented binary supplies the executable size. The counts exclude
process startup, transport, compiler allocations and unrelated allocators.
