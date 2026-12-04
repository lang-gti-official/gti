#include "runtime_text_replay.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <unordered_map>

namespace lang::driver::detail {
namespace {

constexpr std::size_t maxPlanBytes = 16 * 1024 * 1024;
constexpr std::size_t maxEntries = 65536;

void writeNumber(std::string &out, std::size_t value) {
  out += std::to_string(value);
  out += '\n';
}

void writeString(std::string &out, std::string_view value) {
  writeNumber(out, value.size());
  out += value;
}

class Decoder {
public:
  explicit Decoder(std::string_view input) : input(input) {}
  bool number(std::size_t &value) {
    const auto end = input.find('\n');
    if (end == std::string_view::npos || end == 0)
      return false;
    const auto *start = input.data();
    const auto parsed = std::from_chars(start, start + end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != start + end)
      return false;
    input.remove_prefix(end + 1);
    return true;
  }
  bool string(std::string &out) {
    std::size_t length = 0;
    if (!number(length) || length > input.size())
      return false;
    out.assign(input.substr(0, length));
    input.remove_prefix(length);
    return true;
  }
  bool empty() const { return input.empty(); }

private:
  std::string_view input;
};

} // namespace

std::string encodeRuntimeTextReceipt(std::string_view fingerprint,
                                     const LlvmRuntimeTextPlan &plan) {
  if (plan.sites.empty() || plan.sites.size() > maxEntries ||
      plan.fixedText.size() > maxEntries ||
      plan.sites.size() != plan.emittedSites.size())
    return {};
  std::string out;
  writeString(out, fingerprint);
  writeNumber(out, plan.sites.size());
  for (std::size_t i = 0; i < plan.sites.size(); ++i) {
    const auto &site = plan.sites[i];
    if (site.source.size() > maxPlanBytes || site.bytes.size() > maxPlanBytes)
      return {};
    writeString(out, site.source);
    writeNumber(out, site.quoteOffset);
    writeString(out, site.bytes);
    writeNumber(out, plan.emittedSites[i] ? 1 : 0);
    writeNumber(out, site.allowsResize ? 1 : 0);
    if (out.size() > maxPlanBytes)
      return {};
  }
  writeNumber(out, plan.fixedText.size());
  for (const auto &fixed : plan.fixedText) {
    if (fixed.size() > maxPlanBytes)
      return {};
    writeString(out, fixed);
    if (out.size() > maxPlanBytes)
      return {};
  }
  return out;
}

std::optional<RuntimeTextReceipt>
decodeRuntimeTextReceipt(std::string_view bytes) {
  if (bytes.size() > maxPlanBytes)
    return std::nullopt;
  RuntimeTextReceipt receipt;
  Decoder decoder(bytes);
  std::size_t count = 0;
  if (!decoder.string(receipt.sourceFingerprint) ||
      receipt.sourceFingerprint.size() != 64 || !decoder.number(count) ||
      count == 0 || count > maxEntries)
    return std::nullopt;
  for (std::size_t i = 0; i < count; ++i) {
    RuntimeTextLiteral site;
    std::size_t emitted = 0, resize = 0;
    if (!decoder.string(site.source) || site.source.empty() ||
        !decoder.number(site.quoteOffset) || !decoder.string(site.bytes) ||
        !isPlainRuntimeText(site.bytes) || !decoder.number(emitted) ||
        emitted > 1 || !decoder.number(resize) || resize > 1)
      return std::nullopt;
    site.allowsResize = resize != 0;
    receipt.plan.sites.push_back(std::move(site));
    receipt.plan.emittedSites.push_back(emitted != 0);
  }
  if (!decoder.number(count) || count > maxEntries)
    return std::nullopt;
  for (std::size_t i = 0; i < count; ++i) {
    std::string fixed;
    if (!decoder.string(fixed))
      return std::nullopt;
    receipt.plan.fixedText.push_back(std::move(fixed));
  }
  if (!decoder.empty())
    return std::nullopt;
  return receipt;
}

bool matchRuntimeTextSources(const RuntimeTextInputs &inputs,
                             const SourceManager &sources,
                             std::string_view fingerprint,
                             LlvmRuntimeTextPlan &plan, bool replay) {
  if (plan.sites.empty() || plan.sites.size() != plan.emittedSites.size())
    return false;
  std::unordered_map<std::string_view, std::vector<std::size_t>> bySource;
  for (std::size_t i = 0; i < plan.sites.size(); ++i)
    bySource[plan.sites[i].source].push_back(i);
  auto materials = inputs.materials;
  bool changed = false;
  bool hasLocalSite = false;
  for (auto &unit : materials.units) {
    if (unit.id >= inputs.pathsById.size() ||
        unit.id >= inputs.localById.size())
      return false;
    const auto &name = inputs.pathsById[unit.id];
    auto it = bySource.find(name);
    if (it == bySource.end())
      continue;
    const auto *source = sources.find(name);
    if (!source)
      return false;
    const std::string_view current(*source);
    auto &slots = it->second;
    std::sort(slots.begin(), slots.end(), [&](auto a, auto b) {
      return plan.sites[a].quoteOffset < plan.sites[b].quoteOffset;
    });
    std::size_t oldEnd = 0, currentEnd = 0;
    Sha256 original;
    for (auto slot : slots) {
      auto &site = plan.sites[slot];
      if (site.quoteOffset < oldEnd ||
          site.quoteOffset - oldEnd >= current.size() - currentEnd ||
          site.quoteOffset >
              std::numeric_limits<std::size_t>::max() - site.bytes.size() - 2)
        return false;
      const auto quote = currentEnd + (site.quoteOffset - oldEnd);
      if (current[quote] != '"')
        return false;
      const auto close = current.find('"', quote + 1);
      if (close == std::string_view::npos)
        return false;
      const auto text = current.substr(quote + 1, close - quote - 1);
      if (!isPlainRuntimeText(text))
        return false;
      const bool allowed = inputs.localById[unit.id] && plan.emittedSites[slot];
      hasLocalSite |= allowed;
      if (text != site.bytes) {
        if (!replay || !allowed ||
            (!site.allowsResize && text.size() != site.bytes.size()))
          return false;
        changed = true;
      }
      original.update(current.substr(currentEnd, quote - currentEnd + 1));
      original.update(site.bytes);
      original.update("\"");
      oldEnd = site.quoteOffset + site.bytes.size() + 2;
      currentEnd = close + 1;
      if (replay)
        site.bytes.assign(text);
    }
    const auto tail = current.substr(currentEnd);
    if (tail.size() > std::numeric_limits<std::size_t>::max() - oldEnd)
      return false;
    original.update(tail);
    unit.sha256 = original.finishHex();
    unit.bytes = oldEnd + tail.size();
    bySource.erase(it);
  }
  return bySource.empty() && hasLocalSite && (!replay || changed) &&
         buildSourceMaterialsSha256(materials) == fingerprint;
}

} // namespace lang::driver::detail
