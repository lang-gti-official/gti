#include "doc_site_paths.h"

#include "sha256.h"

#include <algorithm>
#include <array>
#include <set>
#include <utility>

namespace lang::driver {
namespace {

constexpr std::string_view hexadecimal = "0123456789abcdef";
// Leaves room for a suffix and an extension within the usual 255 bytes.
constexpr std::size_t maxStem = 120;

bool isUpper(char c) { return c >= 'A' && c <= 'Z'; }
bool isAlphanumeric(char c) {
  return isUpper(c) || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

std::string lower(std::string_view value) {
  std::string result(value);
  for (char &c : result)
    if (isUpper(c))
      c = static_cast<char>(c - 'A' + 'a');
  return result;
}

std::string shortHash(std::string_view value) {
  Sha256 hash;
  hash.update(value);
  return hash.finishHex().substr(0, 12);
}

// Which characters are capitals, as a hexadecimal bit mask. Spellings that
// differ only in case therefore receive different suffixes.
std::string capitalMask(std::string_view stem) {
  std::string digits;
  for (std::size_t i = 0; i < stem.size(); i += 4) {
    unsigned digit = 0;
    for (std::size_t bit = 0; bit < 4 && i + bit < stem.size(); ++bit)
      if (isUpper(stem[i + bit]))
        digit |= 1U << bit;
    digits += hexadecimal[digit];
  }
  while (!digits.empty() && digits.back() == '0')
    digits.pop_back();
  std::reverse(digits.begin(), digits.end());
  return digits;
}

// Windows reserves these names, whatever their case or extension.
bool isDeviceName(std::string_view stem) {
  const std::string base = lower(stem.substr(0, stem.find('.')));
  if (base == "con" || base == "prn" || base == "aux" || base == "nul")
    return true;
  return base.size() == 4 && base[3] >= '0' && base[3] <= '9' &&
         (base.starts_with("com") || base.starts_with("lpt"));
}

std::string makeStem(std::string_view prefix, std::string_view raw) {
  std::string stem = std::string(prefix) + encodeSiteName(raw);
  if (isDeviceName(stem))
    stem.insert(std::min(stem.find('.'), stem.size()), "-");
  if (stem.size() > maxStem)
    stem = stem.substr(0, maxStem - 13) + "-" + shortHash(raw);
  return stem;
}

} // namespace

std::string encodeSiteName(std::string_view raw) {
  if (raw.empty())
    return "-";
  std::string result;
  result.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size(); ++i) {
    const char c = raw[i];
    const bool edge = i == 0 || i + 1 == raw.size();
    if (isAlphanumeric(c) || c == '_' || c == '-' || (c == '.' && !edge)) {
      result += c;
      continue;
    }
    const auto byte = static_cast<unsigned char>(c);
    result += '-';
    result += hexadecimal[byte >> 4U];
    result += hexadecimal[byte & 0xfU];
  }
  return result;
}

std::string percentEncodePath(std::string_view path) {
  std::string result;
  result.reserve(path.size());
  for (const char c : path) {
    if (isAlphanumeric(c) || c == '/' || c == '_' || c == '.' || c == '-' ||
        c == '~') {
      result += c;
      continue;
    }
    const auto byte = static_cast<unsigned char>(c);
    result += '%';
    result += hexadecimal[byte >> 4U];
    result += hexadecimal[byte & 0xfU];
  }
  return result;
}

std::string relativeHref(std::string_view from, std::string_view to,
                         std::string_view anchor) {
  std::string result;
  if (from != to || anchor.empty()) {
    std::size_t shared = 0;
    for (std::size_t i = 0; i < from.size() && i < to.size(); ++i) {
      if (from[i] != to[i])
        break;
      if (from[i] == '/')
        shared = i + 1;
    }
    for (std::size_t i = shared; i < from.size(); ++i)
      if (from[i] == '/')
        result += "../";
    result += percentEncodePath(to.substr(shared));
  }
  if (!anchor.empty())
    result += "#" + percentEncodePath(anchor);
  return result;
}

SitePaths::Id SitePaths::add(Entry entry, char type) {
  const auto [found, inserted] =
      ids.try_emplace({entry.parent, type, entry.key}, entries.size());
  if (inserted)
    entries.push_back(std::move(entry));
  return found->second;
}

SitePaths::Id SitePaths::fixed(Id parent, std::string_view name) {
  return add({.parent = parent,
              .key = std::string(name),
              .stem = std::string(name),
              .extension = {},
              .fixed = true,
              .path = {}},
             '=');
}

SitePaths::Id SitePaths::directory(Id parent, std::string_view key,
                                   std::string_view rawName) {
  return add({.parent = parent,
              .key = std::string(key),
              .stem = makeStem({}, rawName),
              .extension = {},
              .fixed = false,
              .path = {}},
             '/');
}

SitePaths::Id SitePaths::file(Id parent, std::string_view key,
                              std::string_view prefix, std::string_view rawName,
                              std::string_view extension) {
  return add({.parent = parent,
              .key = std::string(key),
              .stem = makeStem(prefix, rawName),
              .extension = std::string(extension),
              .fixed = false,
              .path = {}},
             '.');
}

void SitePaths::assign() {
  std::map<Id, std::vector<Id>> directories;
  for (Id id = 1; id < entries.size(); ++id)
    directories[entries[id].parent].push_back(id);
  // A parent is always registered before its children.
  for (auto &[parent, children] : directories) {
    std::set<std::string> used;
    std::map<std::string, std::size_t> spellings;
    for (const Id id : children)
      ++spellings[lower(entries[id].stem + entries[id].extension)];

    // Undisputed names first, so that no suffixed name can take one.
    std::array<std::vector<std::pair<Id, std::string>>, 4> ranked;
    for (const Id id : children) {
      const Entry &entry = entries[id];
      const std::string mask = capitalMask(entry.stem);
      if (entry.fixed)
        ranked[0].emplace_back(id, entry.stem);
      else if (spellings[lower(entry.stem + entry.extension)] == 1)
        ranked[1].emplace_back(id, entry.stem);
      else if (mask.empty())
        ranked[2].emplace_back(id, entry.stem);
      else
        ranked[3].emplace_back(id, entry.stem + "-" + mask);
    }
    const std::string directory =
        parent == root ? std::string() : entries[parent].path + "/";
    for (auto &rank : ranked) {
      std::sort(rank.begin(), rank.end(),
                [&](const auto &left, const auto &right) {
                  const Entry &a = entries[left.first];
                  const Entry &b = entries[right.first];
                  return std::tie(a.key, a.extension, a.stem) <
                         std::tie(b.key, b.extension, b.stem);
                });
      for (const auto &[id, candidate] : rank) {
        Entry &entry = entries[id];
        std::string name = candidate + entry.extension;
        for (std::size_t attempt = 0; !used.insert(lower(name)).second;
             ++attempt)
          name = entry.stem + "-" +
                 shortHash(entry.key + '\n' + std::to_string(attempt)) +
                 entry.extension;
        entry.path = directory + name;
      }
    }
  }
}

} // namespace lang::driver
