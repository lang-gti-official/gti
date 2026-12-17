#pragma once

#include "gti/driver/build.h"

#include <optional>

namespace lang::driver::detail {

// Remembers that a project library was found up to date, and the files that
// decided it. While those are unchanged, so is the answer.
class CheckedLibrary {
public:
  explicit CheckedLibrary(const ExecutableBuildRequest &);

  [[nodiscard]] std::optional<ProjectLibrarySnapshot> find() const;
  // Nothing is saved unless the process records its inputs.
  void save(const ProjectLibrarySnapshot &) const;

private:
  std::filesystem::path artifact_;
  std::filesystem::path file_;
  std::string key_;
};

} // namespace lang::driver::detail
