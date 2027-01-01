#pragma once

#include <filesystem>
#include <string_view>

namespace lang::driver {
// Which records of earlier builds may have reached this process. A macro proof
// outlives the build and the project, so it is saved only while no record of
// another process can have decided it.
class ProjectRecords {
public:
  // The build is about to use this cache directory and the compiled packages
  // beside it. Call it before anything is written there: the first call for
  // a directory decides whether an earlier build left something in it,
  // whatever that is.
  static void open(const std::filesystem::path &cache);
  // A record written by this process, and one it read back. A second build
  // can write into the same directory while this one runs, so a record that
  // this process did not write counts as another build's, also when the
  // reader then refuses it. A reader that takes an empty file for a missing
  // one need not report it.
  // The memory covers the whole process. A later target can restore what an
  // earlier one recorded and still save its proofs: this process derived
  // those records from a clean start, and the digest shows that the bytes are
  // the ones it wrote.
  static void wrote(std::string_view record);
  static void read(std::string_view record);
  // Whether no other process's record can have been used so far.
  [[nodiscard]] static bool ownOnly();
  // The canonical path of the one cache directory in use. Empty if there is
  // none, or if records of several can have reached this process.
  [[nodiscard]] static std::filesystem::path directory();
};
} // namespace lang::driver
