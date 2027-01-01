#pragma once

#include "../compiler/procedural_services.h"
#include "procedural_identity.h"
#include "procedural_store.h"
#include <charconv>
#include <map>

namespace lang::driver::worker::replay {

// Keep spelling, adjacency, relative origins and binding equivalence. For
// mixed or generated origins keep exact coordinates. All actual spans and
// hygiene identities are supplied by the current caller during derivation.
inline std::string identity(std::string_view library, const Request &q) {
  auto input = q.input;
  auto &s = input.syntax;
  std::map<uint32_t, uint32_t> labels;
  auto label = [&](uint32_t id) {
    if (!id)
      return uint32_t(0);
    return labels.try_emplace(id, labels.size() + 1).first->second;
  };
  input.caller = label(input.caller);
  input.definition = label(input.definition);
  for (auto &t : s.tokens)
    t.expansion = label(t.expansion);
  bool relative = !s.tokens.empty() && s.origins.size() == s.tokens.size();
  for (size_t i = 0; relative && i < s.tokens.size(); ++i) {
    const auto &t = s.tokens[i];
    const auto &span = s.origins[i];
    relative = !t.generated && t.source == s.tokens.front().source &&
               t.source.text() == span.source && t.position >= s.start &&
               span.start >= s.start && span.end >= span.start &&
               span.line >= s.tokens.front().line &&
               t.line >= s.tokens.front().line;
  }
  if (relative) {
    const int line = s.tokens.front().line;
    for (auto &t : s.tokens) {
      t.position -= s.start;
      t.line -= line;
    }
    for (auto &span : s.origins) {
      span.start -= s.start;
      span.end -= s.start;
      span.line -= line;
    }
    s.start = 0;
  }
  const auto bytes = encodeStagedExpansion(input);
  if (bytes.empty())
    return {};
  detail::IdentityBuilder key;
  key.add("format", "gti-native-expansion-v1");
  key.add("library", library);
  key.add("relative", relative);
  key.add("input", bytes);
  key.add("depth", q.depth);
  key.add("nodes", q.limits.nodes);
  key.add("bytes", q.limits.bytes);
  key.add("tokens", q.limits.tokens);
  key.add("syntax-depth", q.limits.depth);
  return key.finish();
}

// Only typed references contain a generation. Never rewrite ordinary
// integers even if their bits happen to resemble a reference.
inline void rebase(Response &out, const Request &q, bool saving) {
  using namespace macro_abi;
  using procedural::Slot;
  auto &p = out.packet;
  const auto from = saving ? q.generation : 0;
  const auto to = saving ? 0 : q.generation;
  require(p[Generation] == from && p[RequestIdentity] == (saving ? q.id : 0));
  p[Generation] = to;
  p[RequestIdentity] = saving ? 0 : q.id;
  auto reference = [&](uint64_t &v, Slot slot) {
    if (!v || slot == Slot::None || slot == Slot::Index ||
        slot == Slot::Boolean)
      return;
    require((v >> 24) == from);
    v = (v & 0xffffff) | (to << 24);
  };
  reference(p[Input], Slot::Tokens);
  reference(p[Result], Slot::Expression);
  for (auto &e : out.edges) {
    require(e.site && e.site <= q.sites.size());
    auto signature = procedural::serviceSignature(q.sites[e.site - 1].kind);
    reference(e.first, signature.parameters[0]);
    reference(e.second, signature.parameters[1]);
    reference(e.third, signature.parameters[2]);
    reference(e.answer, signature.result);
  }
}

class Entry {
  std::string key;
  saved::Store store;

public:
  Entry(std::string_view library, const Request &q)
      : key(identity(library, q)), store(key, saved::Record::Expansion) {}
  bool available() const { return store.available(); }

  std::optional<MirProceduralEvaluation> lookup(const ProceduralLowering &plan,
                                                MirProceduralRequest &r,
                                                const Request &q) {
    std::string bytes;
    if (!available() ||
        store.read(maxBytes, bytes) != saved::Store::Lookup::Hit)
      return {};
    InputBroker broker(plan, r, q);
    Response out;
    try {
      auto end = bytes.find('\n');
      size_t size = 0;
      require(end != bytes.npos);
      auto parsed = std::from_chars(bytes.data(), bytes.data() + end, size);
      require(parsed.ec == std::errc{} && parsed.ptr == bytes.data() + end &&
              size % 64 == 0 && size <= bytes.size() - end - 1);
      auto observations = std::string_view(bytes).substr(end + 1, size);
      out =
          Response::decode(std::string_view(bytes).substr(end + 1 + size), key);
      rebase(out, q, false);
      if (!broker.prepareReplay(out, observations))
        return {};
    } catch (const SyntaxError &) {
      throw;
    } catch (const std::runtime_error &) {
      return {};
    }
    // No fallback after publication has started.
    return broker.finish(out);
  }
  void save(Response &out, const Request &q, const std::string &observations,
            const std::function<bool()> &cancelled) {
    if (!available() || (cancelled && cancelled()))
      return;
    rebase(out, q, true);
    out.receipt = observations.empty() ? std::string{} : digest(observations);
    auto bytes = std::to_string(observations.size()) + "\n" + observations +
                 out.encode(key);
    if (bytes.size() <= maxBytes)
      store.publish(bytes, cancelled);
  }
};
} // namespace lang::driver::worker::replay
