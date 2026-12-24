#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace lang::driver {

// Spells any byte string with [A-Za-z0-9_.-] only, so the result is a safe
// file name, URL segment and element id on every platform. Distinct inputs
// may share a spelling; SitePaths and page anchors separate them.
[[nodiscard]] std::string encodeSiteName(std::string_view raw);

// Percent-encodes everything outside the URL-safe characters, keeping '/'.
[[nodiscard]] std::string percentEncodePath(std::string_view path);

// Relative link between two site paths, or only the fragment on one page.
[[nodiscard]] std::string relativeHref(std::string_view from,
                                       std::string_view to,
                                       std::string_view anchor = {});

// Allocates file names that stay distinct on case-insensitive file systems.
// Register every entry, then assign(); the result does not depend on the
// registration order.
class SitePaths {
public:
  using Id = std::size_t;
  static constexpr Id root = 0;

  SitePaths() : entries(1) {}

  // Keeps the exact name; other entries of the directory give way.
  Id fixed(Id parent, std::string_view name);
  // `key` identifies the entry within its parent. The same key returns the
  // same entry.
  Id directory(Id parent, std::string_view key, std::string_view rawName);
  Id file(Id parent, std::string_view key, std::string_view prefix,
          std::string_view rawName, std::string_view extension = ".html");

  void assign();
  [[nodiscard]] const std::string &path(Id id) const {
    return entries[id].path;
  }

private:
  struct Entry {
    Id parent = root;
    std::string key;
    std::string stem;
    std::string extension;
    bool fixed = false;
    std::string path;
  };
  Id add(Entry entry, char type);

  std::vector<Entry> entries;
  std::map<std::tuple<Id, char, std::string>, Id> ids;
};

} // namespace lang::driver
