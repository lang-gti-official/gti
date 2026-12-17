#pragma once

namespace lang::cli {

// Serves `operator new` from thread-local lists of blocks, where that is
// supported. A compilation allocates many small objects and frees most of them
// only when it ends, for which this takes about a third less time than malloc.
void startCompilerHeap();

} // namespace lang::cli
