// A macro proof is saved only while every record this process used is its own.
#include "gti/driver/project_records.h"
#include "unit_test.h"
#include <cstdlib>
#include <filesystem>
#include <iostream>

namespace {
using lang::driver::ProjectRecords;
void require(bool ok, const char *what) {
  if (!ok) {
    std::cerr << what << '\n';
    std::exit(1);
  }
}
std::filesystem::path fresh(const char *name) {
  const auto path = std::filesystem::path(name);
  std::filesystem::remove_all(path);
  return path;
}
} // namespace

// Each case has its own process: the answer covers the whole process.
GTI_UNIT_TEST(project_records_own) {
  const auto cache = fresh("project-records-own") / "cache";
  ProjectRecords::open(cache);
  std::filesystem::create_directories(cache);
  ProjectRecords::open(cache);
  require(ProjectRecords::ownOnly(), "a directory this build made counts");
  ProjectRecords::wrote("record");
  ProjectRecords::read("record");
  require(ProjectRecords::ownOnly(), "a record this build wrote counts");
  require(ProjectRecords::directory() == std::filesystem::canonical(cache),
          "the only cache directory has no name");
  ProjectRecords::open(cache.parent_path() / "second");
  require(ProjectRecords::directory().empty(),
          "one of two directories is named");
  ProjectRecords::read("another");
  require(!ProjectRecords::ownOnly(), "another build's record does not count");
  ProjectRecords::wrote("another");
  require(!ProjectRecords::ownOnly(), "the answer must not change back");
  std::filesystem::remove_all(cache.parent_path());
  return 0;
}

GTI_UNIT_TEST(project_records_earlier) {
  const auto cache = fresh("project-records-earlier") / "cache";
  std::filesystem::create_directories(cache);
  ProjectRecords::open(cache);
  require(!ProjectRecords::ownOnly(), "an earlier directory does not count");
  std::filesystem::remove_all(cache.parent_path());
  return 0;
}

GTI_UNIT_TEST(project_records_packages) {
  const auto build = fresh("project-records-packages");
  std::filesystem::create_directories(build / "packages");
  ProjectRecords::open(build / "cache");
  require(!ProjectRecords::ownOnly(), "an earlier package does not count");
  std::filesystem::remove_all(build);
  return 0;
}
