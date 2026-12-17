#pragma once

#include "gti/application_functions.h"

#include <filesystem>
#include <optional>
#include <vector>

namespace lang::frontend_shadow {

// An in-process differential probe. No result is installed in the frontend.
enum class Profile { Build, Editor };
enum class Decision { Cold, Interface, Body, Dependency, Cycle, Hit };

struct Record {
  std::string body;
  std::string identity;
  ApplicationFunction summary;
  std::vector<std::string> demands;
};

struct Revision {
  Profile profile;
  std::filesystem::path path;
  std::vector<std::string> outline;
  std::map<std::string, Record> functions;
};

struct Report {
  std::map<std::string, Decision> decisions;
  std::map<std::string, std::vector<std::string>> replayed;
  std::set<std::string> mismatches;
};

// No revision for incomplete analysis or inputs outside the audited subset.
[[nodiscard]] std::optional<Revision>
analyze(Profile, const std::filesystem::path &, const std::string &source);
[[nodiscard]] Report compare(const Revision *previous, const Revision &fresh);

} // namespace lang::frontend_shadow
