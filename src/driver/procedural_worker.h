#pragma once
#include <optional>
namespace lang::driver::worker {
int workerMain();
// The worker's own invocation, in either of its modes (validating or not):
// an engaged result is the worker's exit status. Every executable that may be
// started as a worker (its compiler's own image) dispatches through this.
std::optional<int> serveWorker(int argc, char **argv);
// Called once after CLI option parsing and before any analysis threads.
void disableLibraryCache();
// Run before the host starts analysis threads. An engaged result exits
// immediately (child invocation or invalid configuration).
std::optional<int> configure(int argc, char **argv);
} // namespace lang::driver::worker
