#pragma once
#include <optional>
namespace lang::driver::worker {
int workerMain(bool resident = false);
// Called once after CLI option parsing and before any analysis threads.
void disableLibraryCache();
// Run before the host starts analysis threads. An engaged result exits
// immediately (child invocation or invalid configuration).
std::optional<int> configure(int argc, char **argv);
// Ends the idle workers of this process now. For a host that leaves without
// running exit handlers; elsewhere they do the same.
void endWorkers();
} // namespace lang::driver::worker
