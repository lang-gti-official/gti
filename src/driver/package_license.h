#pragma once

#include "spdx_ids.h"

#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>

namespace lang::driver::detail {
inline bool licenseSpace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
         c == '\v';
}
inline bool nonblankPackageText(std::string_view value) {
  return std::any_of(value.begin(), value.end(),
                     [](char c) { return !licenseSpace(c); });
}

// This is a spelling check only. Publication additionally requires an exact
// entry in the validated archive; it never follows a license-file host path.
inline bool validPackageLicenseFile(std::string_view path) {
  if (path.empty() || path.size() > 4096 || path.find('\\') != path.npos ||
      path.find(':') != path.npos || path.find('\0') != path.npos) {
    return false;
  }
  while (!path.empty()) {
    const auto slash = path.find('/');
    const auto component = path.substr(0, slash);
    if (component.empty() || component == "." || component == "..") {
      return false;
    }
    if (slash == path.npos) {
      return true;
    }
    path.remove_prefix(slash + 1);
  }
  return false;
}

// Only recognition is needed, so AND/OR precedence cannot change the result.
// WITH binds only to a simple expression, never a parenthesized expression.
class PackageLicenseParser {
public:
  PackageLicenseParser(std::string_view input, bool hasLicenseFile)
      : input(input), hasLicenseFile(hasLicenseFile) {}
  bool valid() {
    if (input.size() > 4096) {
      return false;
    }
    const bool result = expression(0);
    space();
    return result && cursor == input.size();
  }

private:
  std::string_view input;
  std::size_t cursor = 0;
  bool hasLicenseFile;

  void space() {
    while (cursor < input.size() && licenseSpace(input[cursor])) {
      ++cursor;
    }
  }
  std::string_view word() {
    space();
    const auto start = cursor;
    while (cursor < input.size()) {
      const auto c = input[cursor];
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.')) {
        break;
      }
      ++cursor;
    }
    return input.substr(start, cursor - start);
  }
  template <std::size_t N>
  bool listed(std::string_view id, const std::string_view (&ids)[N]) {
    std::string folded(id);
    for (auto &c : folded) {
      if (c >= 'A' && c <= 'Z') {
        c = static_cast<char>(c - 'A' + 'a');
      }
    }
    return std::binary_search(std::begin(ids), std::end(ids), folded);
  }
  bool term(unsigned depth) {
    space();
    if (cursor < input.size() && input[cursor] == '(') {
      ++cursor;
      if (depth >= 32 || !expression(depth + 1)) {
        return false;
      }
      space();
      return cursor < input.size() && input[cursor++] == ')';
    }
    const auto id = word();
    const bool reference = id.starts_with("LicenseRef-") && id.size() > 11;
    if (reference ? !hasLicenseFile : !listed(id, spdxLicenses)) {
      return false;
    }
    if (cursor < input.size() && input[cursor] == '+') {
      if (reference) {
        return false;
      }
      ++cursor;
    }
    const auto end = cursor;
    if (word() == "WITH") {
      // SPDX requires whitespace on both sides of WITH.
      if (end == input.size() || !licenseSpace(input[end]) ||
          cursor == input.size() || !licenseSpace(input[cursor])) {
        return false;
      }
      return listed(word(), spdxExceptions);
    }
    cursor = end;
    return true;
  }
  bool expression(unsigned depth) {
    if (!term(depth)) {
      return false;
    }
    for (;;) {
      space();
      if (cursor == input.size() || input[cursor] == ')') {
        return true;
      }
      if (cursor > 0 && !licenseSpace(input[cursor - 1]) &&
          input[cursor - 1] != ')') {
        return false;
      }
      const auto op = word();
      if ((op != "AND" && op != "OR") || cursor == input.size() ||
          (!licenseSpace(input[cursor]) && input[cursor] != '(') ||
          !term(depth)) {
        return false;
      }
    }
  }
};
} // namespace lang::driver::detail
