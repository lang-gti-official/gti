#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sha256.h"

// GTIPKG2: magic, LE32 count, LE64 index bytes, LE64 data bytes.
// Each sorted index record is LE32 path bytes, LE64 data offset, LE64 stored
// bytes, LE64 raw bytes, flags (bit 0 executable, bit 1 LZ4 block), 32 raw
// SHA-256 bytes, then path bytes. Data blobs are contiguous in index order.
// The root gti.toml is an ordinary indexed file whose contents are the
// manifest.
namespace gtipkg {
struct Entry {
  std::string path, contents;
  bool executable = false;
};
namespace detail {
constexpr std::size_t archiveLimit = 256U * 1024U * 1024U;
constexpr std::size_t fileLimit = 64U * 1024U * 1024U;
constexpr std::string_view v1Magic = "GTIPKG1\n";
constexpr std::string_view v2Magic = "GTIPKG2\n";
[[noreturn]] inline void fail(const char *message) {
  throw std::runtime_error(message);
}
inline std::string folded(std::string text) {
  for (auto &c : text)
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c - 'A' + 'a');
  return text;
}
inline void validate(const std::vector<Entry> &entries) {
  if (entries.empty() || entries.size() > 10000)
    fail("invalid file count");
  std::vector<std::pair<std::string, std::string_view>> paths;
  paths.reserve(entries.size());
  std::size_t bytes = v1Magic.size() + 4;
  bool manifest = false;
  for (const auto &entry : entries) {
    const auto &path = entry.path;
    if (path.empty() || path.size() > 4096 || path.front() == '/' ||
        path.back() == '/' || entry.contents.size() > fileLimit)
      fail("invalid path or oversized file");
    std::size_t start = 0;
    for (;;) {
      const auto slash = path.find('/', start);
      const auto component =
          path.substr(start, slash == path.npos ? slash : slash - start);
      if (component.empty() || component == "." || component == ".." ||
          component.back() == '.' || component.back() == ' ' ||
          !std::all_of(component.begin(), component.end(), [](unsigned char c) {
            return c >= 0x20 && c <= 0x7e && c != '\\' && c != ':' &&
                   c != '*' && c != '?' && c != '"' && c != '<' && c != '>' &&
                   c != '|';
          }))
        fail("nonportable path");
      const auto key = folded(component);
      const auto stem = key.substr(0, key.find('.'));
      if (key == ".git" || key == ".env" || key.starts_with(".env.") ||
          (start == 0 && (key == "build" || key == "toolchain" ||
                          key == "node_modules" || key == "gti.lock")) ||
          stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
          (stem.size() == 4 &&
           (stem.starts_with("com") || stem.starts_with("lpt")) &&
           stem.back() >= '1' && stem.back() <= '9'))
        fail("reserved, generated or credential-bearing path");
      if (slash == path.npos)
        break;
      start = slash + 1;
    }
    // Sort by folded components, with each directory adjacent to its
    // descendants. One key per path avoids storing every ancestor prefix.
    auto key = folded(path);
    std::replace(key.begin(), key.end(), '/', '\0');
    paths.emplace_back(std::move(key), path);
    manifest |= path == "gti.toml";
    if (path == "gti.toml" && entry.executable)
      fail("executable manifest");
    bytes += 13 + path.size() + entry.contents.size();
    if (bytes > archiveLimit)
      fail("archive exceeds 256 MiB");
  }
  std::sort(paths.begin(), paths.end());
  for (std::size_t i = 1; i < paths.size(); ++i) {
    const auto &[a, originalA] = paths[i - 1];
    const auto &[b, originalB] = paths[i];
    if (b.starts_with(a) && (b.size() == a.size() || b[a.size()] == '\0'))
      fail("duplicate file or file/directory collision");
    // Siblings may differ in case in their own names. Every shared
    // directory component must have exactly the same spelling.
    bool different = false;
    for (std::size_t j = 0; j < a.size() && j < b.size() && a[j] == b[j]; ++j) {
      different |= originalA[j] != originalB[j];
      if (a[j] == '\0' && different)
        fail("path collision");
    }
  }
  if (!manifest)
    fail("missing root gti.toml");
}
inline void put(std::string &out, std::uint64_t value, unsigned width) {
  for (unsigned i = 0; i < width; ++i)
    out += static_cast<char>((value >> (8U * i)) & 255U);
}
inline std::uint64_t get(std::string_view &in, unsigned width) {
  if (in.size() < width)
    fail("truncated record");
  std::uint64_t value = 0;
  for (unsigned i = 0; i < width; ++i)
    value |= static_cast<std::uint64_t>(static_cast<unsigned char>(in[i]))
             << (8U * i);
  in.remove_prefix(width);
  return value;
}

inline std::string digest(std::string_view bytes) {
  lang::driver::Sha256 hash;
  hash.update(bytes);
  const auto hex = hash.finishHex();
  std::string result;
  result.reserve(32);
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    const auto digit = [](char c) -> unsigned {
      return c <= '9' ? c - '0' : c - 'a' + 10;
    };
    result += static_cast<char>((digit(hex[i]) << 4) | digit(hex[i + 1]));
  }
  return result;
}
inline void length(std::string &out, std::size_t amount) {
  while (amount >= 255) {
    out += static_cast<char>(255);
    amount -= 255;
  }
  out += static_cast<char>(amount);
}
inline std::string lz4Compress(std::string_view raw) {
  std::string out;
  std::vector<std::size_t> table(std::min<std::size_t>(65536, raw.size()),
                                 raw.size());
  const auto key = [&](std::size_t p) -> unsigned {
    const auto *s = reinterpret_cast<const unsigned char *>(raw.data() + p);
    std::uint32_t word = std::uint32_t(s[0]) | (std::uint32_t(s[1]) << 8) |
                         (std::uint32_t(s[2]) << 16) |
                         (std::uint32_t(s[3]) << 24);
    return ((word * 2654435761U) >> 16) % table.size();
  };
  std::size_t anchor = 0, i = 0;
  while (i + 12 <= raw.size()) {
    const auto slot = key(i);
    const auto match = table[slot];
    table[slot] = i;
    if (match == raw.size() || i - match > 65535 ||
        raw.substr(i, 4) != raw.substr(match, 4)) {
      ++i;
      continue;
    }
    std::size_t matchLength = 4;
    while (i + matchLength + 5 < raw.size() &&
           raw[match + matchLength] == raw[i + matchLength])
      ++matchLength;
    const auto literalLength = i - anchor;
    out += static_cast<char>((std::min<std::size_t>(literalLength, 15) << 4) |
                             std::min<std::size_t>(matchLength - 4, 15));
    if (literalLength >= 15)
      length(out, literalLength - 15);
    out.append(raw.substr(anchor, literalLength));
    put(out, i - match, 2);
    if (matchLength - 4 >= 15)
      length(out, matchLength - 4 - 15);
    i += matchLength;
    anchor = i;
  }
  const auto remaining = raw.size() - anchor;
  out += static_cast<char>(std::min<std::size_t>(remaining, 15) << 4);
  if (remaining >= 15)
    length(out, remaining - 15);
  out.append(raw.substr(anchor));
  return out;
}
inline std::string lz4Decompress(std::string_view compressed,
                                 std::size_t rawSize) {
  std::string out;
  out.reserve(rawSize);
  bool hadMatch = false;
  while (!compressed.empty()) {
    const auto token = get(compressed, 1);
    std::size_t literalLength = token >> 4;
    if (literalLength == 15) {
      std::uint64_t extension;
      do {
        extension = get(compressed, 1);
        literalLength += extension;
        if (literalLength > rawSize)
          fail("invalid LZ4 literal length");
      } while (extension == 255);
    }
    if (literalLength > rawSize - out.size() ||
        literalLength > compressed.size())
      fail("invalid LZ4 literals");
    out.append(compressed.substr(0, literalLength));
    compressed.remove_prefix(literalLength);
    if (compressed.empty()) {
      if (hadMatch && literalLength < 5)
        fail("invalid LZ4 final literals");
      if ((token & 15) != 0)
        fail("invalid LZ4 final token");
      break;
    }
    const auto distance = get(compressed, 2);
    if (distance == 0 || distance > out.size())
      fail("invalid LZ4 offset");
    std::size_t matchLength = (token & 15) + 4;
    if ((token & 15) == 15) {
      std::uint64_t extension;
      do {
        extension = get(compressed, 1);
        matchLength += extension;
        if (matchLength > rawSize)
          fail("invalid LZ4 match length");
      } while (extension == 255);
    }
    if (rawSize - out.size() < 12 || matchLength > rawSize - out.size() - 5)
      fail("invalid LZ4 match length");
    hadMatch = true;
    for (std::size_t j = 0; j < matchLength; ++j)
      out += out[out.size() - distance];
  }
  if (out.size() != rawSize)
    fail("invalid LZ4 decoded size");
  return out;
}
inline std::vector<Entry> decodeV1(std::string_view bytes) {
  bytes.remove_prefix(v1Magic.size());
  const auto count = get(bytes, 4);
  if (count == 0 || count > 10000)
    fail("invalid file count");
  std::vector<Entry> entries;
  entries.reserve(count);
  for (std::uint64_t i = 0; i < count; ++i) {
    const auto pathSize = get(bytes, 4), dataSize = get(bytes, 8),
               executable = get(bytes, 1);
    if (pathSize > 4096 || dataSize > fileLimit || executable > 1 ||
        pathSize > bytes.size() || dataSize > bytes.size() - pathSize)
      fail("invalid or truncated file");
    entries.push_back({std::string(bytes.substr(0, pathSize)),
                       std::string(bytes.substr(pathSize, dataSize)),
                       executable != 0});
    bytes.remove_prefix(pathSize + dataSize);
  }
  if (!bytes.empty())
    fail("trailing bytes");
  validate(entries);
  return entries;
}
} // namespace detail

inline std::string encode(std::vector<Entry> entries) {
  detail::validate(entries);
  std::sort(entries.begin(), entries.end(),
            [](const auto &a, const auto &b) { return a.path < b.path; });
  std::string index, data;
  for (const auto &entry : entries) {
    const auto compressed = detail::lz4Compress(entry.contents);
    const bool useCompressed = compressed.size() < entry.contents.size();
    const auto &stored = useCompressed ? compressed : entry.contents;
    detail::put(index, entry.path.size(), 4);
    detail::put(index, data.size(), 8);
    detail::put(index, stored.size(), 8);
    detail::put(index, entry.contents.size(), 8);
    detail::put(index, unsigned(entry.executable) | (useCompressed ? 2U : 0U),
                1);
    index += detail::digest(entry.contents);
    index += entry.path;
    data += stored;
    if (detail::v2Magic.size() + 20 + index.size() + data.size() >
        detail::archiveLimit)
      detail::fail("archive exceeds 256 MiB");
  }
  std::string out(detail::v2Magic);
  detail::put(out, entries.size(), 4);
  detail::put(out, index.size(), 8);
  detail::put(out, data.size(), 8);
  out += index;
  out += data;
  return out;
}
inline std::vector<Entry> decode(std::string_view bytes) {
  if (bytes.size() > detail::archiveLimit)
    detail::fail("oversized archive");
  if (bytes.starts_with(detail::v1Magic))
    return detail::decodeV1(bytes);
  if (!bytes.starts_with(detail::v2Magic))
    detail::fail("unknown format");
  bytes.remove_prefix(detail::v2Magic.size());
  const auto count = detail::get(bytes, 4);
  const auto indexSize = detail::get(bytes, 8);
  const auto dataSize = detail::get(bytes, 8);
  if (count == 0 || count > 10000 || indexSize > bytes.size() ||
      dataSize != bytes.size() - indexSize || indexSize < count * 61)
    detail::fail("invalid archive header");
  auto index = bytes.substr(0, indexSize);
  auto data = bytes.substr(indexSize);
  struct Record {
    std::string path, digest;
    std::size_t offset, stored, raw;
    unsigned flags;
  };
  std::vector<Record> records;
  records.reserve(count);
  std::size_t nextOffset = 0;
  std::size_t rawTotal = detail::v1Magic.size() + 4;
  std::string previousPath;
  for (std::uint64_t i = 0; i < count; ++i) {
    const auto pathSize = detail::get(index, 4), offset = detail::get(index, 8),
               stored = detail::get(index, 8), raw = detail::get(index, 8),
               flags = detail::get(index, 1);
    if (pathSize == 0 || pathSize > 4096 || index.size() < 32 ||
        pathSize > index.size() - 32 || offset != nextOffset ||
        stored > data.size() - nextOffset || raw > detail::fileLimit ||
        flags > 3 || ((flags & 2) == 0 && stored != raw) ||
        ((flags & 2) != 0 && (stored == 0 || stored >= raw)))
      detail::fail("invalid archive index");
    auto digest = std::string(index.substr(0, 32));
    index.remove_prefix(32);
    auto path = std::string(index.substr(0, pathSize));
    index.remove_prefix(pathSize);
    if (!previousPath.empty() && !(previousPath < path))
      detail::fail("unsorted archive index");
    previousPath = path;
    nextOffset += stored;
    if (rawTotal > detail::archiveLimit - 13 - pathSize - raw)
      detail::fail("archive exceeds 256 MiB uncompressed");
    rawTotal += 13 + pathSize + raw;
    records.push_back({std::move(path), std::move(digest), std::size_t(offset),
                       std::size_t(stored), std::size_t(raw), unsigned(flags)});
  }
  if (!index.empty() || nextOffset != data.size())
    detail::fail("invalid archive layout");
  std::vector<Entry> entries;
  entries.reserve(count);
  for (const auto &record : records) {
    auto stored = data.substr(record.offset, record.stored);
    std::string contents = record.flags & 2
                               ? detail::lz4Decompress(stored, record.raw)
                               : std::string(stored);
    if (detail::digest(contents) != record.digest)
      detail::fail("archive digest mismatch");
    entries.push_back(
        {record.path, std::move(contents), bool(record.flags & 1)});
  }
  detail::validate(entries);
  return entries;
}
} // namespace gtipkg
