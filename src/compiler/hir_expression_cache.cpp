#include "gti/hir_expression_cache.h"
#include "gti/hir.h"
#include <limits>
#include <map>

namespace lang {
namespace {
constexpr std::size_t maxRow = 32 * 1024;
constexpr std::size_t maxTotal = 4 * 1024 * 1024;
constexpr std::size_t maxEntries = 4096;
void word(std::string &out, std::uint32_t n) {
  for (unsigned i = 0; i < 4; ++i)
    out.push_back(static_cast<char>(n >> (8 * i)));
}
std::uint32_t readWord(std::string_view &s) {
  std::uint32_t n = 0;
  for (unsigned i = 0; i < 4; ++i)
    n |= std::uint32_t(static_cast<unsigned char>(s[i])) << (8 * i);
  s.remove_prefix(4);
  return n;
}
} // namespace
std::string HirExpressionCache::key(const HirBody &body) const {
  if (body.values.empty() || body.fullExpressions.empty() ||
      body.values.size() > maxRow / 12 ||
      body.fullExpressions.size() > maxRow / 4)
    return {};
  // These are all inputs to assignFullExpression: initial labels are zero,
  // node position breaks duplicate-ID ties, and every edge has identical
  // traversal semantics (operand, sequenced input, or receiver).
  std::string bytes;
  bool valid = true;
  const auto append = [&](std::size_t n) {
    if (n > std::numeric_limits<std::uint32_t>::max() || bytes.size() >= maxRow)
      valid = false;
    else
      word(bytes, static_cast<std::uint32_t>(n));
  };
  // A completed value graph uses program-wide labels. They can all shift
  // when another consumer instantiates a different function first. Keep
  // zero separate and preserve every relative edge, including missing,
  // repeated and out-of-order targets. The old key began with a positive
  // number of values and must never match this representation.
  append(0);
  const auto base = body.values.front().id;
  const auto value = [&](HirValueId id) {
    if (id == 0) {
      append(0);
      return;
    }
    const auto delta = id >= base ? id - base : base - id;
    if (delta > (std::numeric_limits<std::uint32_t>::max() - 2) / 2) {
      valid = false;
      return;
    }
    append(2 * delta + (id >= base ? 1 : 2));
  };
  append(body.values.size());
  for (const auto &v : body.values) {
    if (v.fullExpression || !valid)
      return {};
    value(v.id);
    append(v.operands.size() + v.sequencedInputs.size() +
           v.receiver.has_value());
    for (auto id : v.operands)
      value(id);
    for (auto id : v.sequencedInputs)
      value(id);
    if (v.receiver)
      value(*v.receiver);
  }
  append(body.fullExpressions.size());
  for (const auto &e : body.fullExpressions) {
    if (!valid)
      return {};
    append(e.id);
    append(e.roots.size());
    for (auto id : e.roots)
      value(id);
  }
  return valid ? std::move(bytes) : std::string{};
}
bool HirExpressionCache::apply(const std::string &key, HirBody &body) {
  auto local = rows.find(key);
  Row *row;
  if (local != rows.end())
    row = &local->second;
  else {
    auto package = packageRows.find(key);
    if (package == packageRows.end())
      return false;
    row = &package->second;
  }
  if (row->groups.size() != body.values.size() * 4)
    return false;
  std::string_view groups = row->groups;
  for (auto copy = groups; !copy.empty();)
    if (readWord(copy) > body.fullExpressions.size())
      return false;
  for (auto &v : body.values)
    v.fullExpression = readWord(groups);
  hits += row->restored;
  row->used = true;
  return true;
}
void HirExpressionCache::remember(std::string key, const HirBody &body) {
  const auto cost = key.size() + body.values.size() * 4 + 8;
  if (key.empty() || rows.size() >= maxEntries || size + cost > maxTotal)
    return;
  std::string groups;
  for (const auto &v : body.values)
    word(groups, static_cast<std::uint32_t>(v.fullExpression));
  if (rows.try_emplace(std::move(key), Row{std::move(groups), false, true})
          .second)
    size += cost;
}
std::string HirExpressionCache::snapshot() const {
  std::string bytes;
  bytes.reserve(size);
  std::map<std::string_view, std::string_view> used;
  for (const auto &[key, row] : rows)
    if (row.used)
      used.emplace(key, row.groups);
  for (const auto &[key, groups] : used) {
    word(bytes, static_cast<std::uint32_t>(key.size()));
    word(bytes, static_cast<std::uint32_t>(groups.size()));
    bytes += key;
    bytes += groups;
  }
  return bytes;
}
void HirExpressionCache::restore(std::string_view bytes) {
  if (bytes.size() > maxTotal)
    return;
  HirExpressionCache next;
  next.size = bytes.size();
  while (!bytes.empty()) {
    if (bytes.size() < 8 || next.rows.size() >= maxEntries)
      return;
    const auto k = readWord(bytes), v = readWord(bytes);
    if (!k || k > maxRow || k % 4 || !v || v > maxRow || v % 4 ||
        k + v > bytes.size())
      return;
    if (!next.rows
             .try_emplace(std::string(bytes.substr(0, k)),
                          Row{std::string(bytes.substr(k, v)), true, false})
             .second)
      return;
    bytes.remove_prefix(k + v);
  }
  *this = std::move(next);
}
void HirExpressionCache::importSnapshot(std::string_view bytes) {
  HirExpressionCache dependency;
  dependency.restore(bytes);
  for (auto it = dependency.rows.begin(); it != dependency.rows.end();) {
    const auto cost = it->first.size() + it->second.groups.size() + 8;
    if (packageRows.size() >= maxEntries || cost > maxTotal - packageSize)
      break;
    auto node = dependency.rows.extract(it++);
    if (!rows.contains(node.key()) &&
        packageRows.insert(std::move(node)).inserted)
      packageSize += cost;
  }
}
} // namespace lang
