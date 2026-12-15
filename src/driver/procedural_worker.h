#pragma once
#include <optional>
namespace lang::driver::worker {
int workerMain();
// Run before the host starts analysis threads. An engaged result exits
// immediately (child invocation or invalid configuration).
std::optional<int> configure(int argc, char **argv);
} // namespace lang::driver::worker
