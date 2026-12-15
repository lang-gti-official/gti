#include "procedural_protocol.h"
#include "../compiler/procedural_services.h"
#include "gti/parser.h"
#include "sha256.h"
#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <variant>

namespace lang {
StagedExpansion ProceduralTransport::snapshot(MirProceduralRequest &r) {
  auto &a = r.arena;
  StagedExpansion result;
  result.syntax = *a.materialize(a.get(r.input));
  result.caller = a.callerContext_;
  result.definition = a.definitionContext_;
  result.storage = *a.budget_;
  return result;
}
void ProceduralTransport::publish(MirProceduralRequest &r,
                                  const StagedExpansion &input,
                                  SyntaxBudget updated) {
  auto &a = r.arena;
  (void)a.get(r.input); // Recheck generation and cancellation at commit.
  driver::worker::require(a.definitionContext_ == input.definition &&
                          a.callerContext_ == input.caller);
  auto &b = *a.budget_;
  driver::worker::require(b.nodes == input.storage.nodes &&
                          b.bytes == input.storage.bytes &&
                          b.tokens == input.storage.tokens);
  b = updated;
}
} // namespace lang
namespace lang::driver::worker {
using namespace macro_abi;
void require(bool ok) {
  if (!ok)
    throw std::runtime_error("invalid procedural worker contract");
}
std::string digest(std::string_view bytes) {
  Sha256 hash;
  hash.update(bytes);
  return hash.finishHex();
}
namespace {
struct Writer {
  std::string bytes;
  void put(Word w) {
    require(bytes.size() <= maxBytes - 8);
    for (unsigned i = 0; i < 8; ++i)
      bytes.push_back(static_cast<char>((w >> (i * 8)) & 255));
  }
  void text(std::string_view s) {
    put(s.size());
    require(s.size() <= maxBytes - bytes.size());
    bytes.append(s);
  }
};
struct Reader {
  std::string_view bytes;
  Word get() {
    require(bytes.size() >= 8);
    Word w = 0;
    for (unsigned i = 0; i < 8; ++i)
      w |= Word(static_cast<unsigned char>(bytes[i])) << (i * 8);
    bytes.remove_prefix(8);
    return w;
  }
  std::string text() {
    auto n = get();
    require(n <= bytes.size());
    std::string s(bytes.substr(0, n));
    bytes.remove_prefix(n);
    return s;
  }
};
std::string host() {
  const auto t = TargetInfo::host();
  return t.arch + "-" + t.vendor + "-" + t.os;
}
bool sameBudget(SyntaxBudget x, SyntaxBudget y) {
  return x.nodes == y.nodes && x.tokens == y.tokens && x.bytes == y.bytes;
}
} // namespace
std::string Request::encode() const {
  Writer w;
  w.put(protocol);
  w.put(macro_abi::syntaxVersion);
  w.text(host());
  w.text(symbol);
  w.text(image);
  w.put(id);
  w.put(generation);
  w.put(depth);
  w.put(limits.nodes);
  w.put(limits.bytes);
  w.put(limits.tokens);
  w.put(limits.depth);
  auto encoded = encodeStagedExpansion(input);
  require(!encoded.empty());
  w.text(encoded);
  w.put(static_cast<Word>(grammar));
  w.put(literals.size());
  for (const auto &literal : literals)
    w.text(literal);
  w.put(sites.size());
  for (auto &s : sites) {
    w.put(s.id);
    w.put(static_cast<Word>(s.kind));
    w.put(s.arity);
    w.put(s.owner);
    w.put(s.block);
    w.put(s.instruction);
  }
  return w.bytes;
}
Request Request::decode(std::string_view bytes) {
  require(bytes.size() <= maxBytes);
  Reader r{bytes};
  require(r.get() == protocol && r.get() == macro_abi::syntaxVersion &&
          r.text() == host());
  Request q{};
  q.symbol = r.text();
  q.image = r.text();
  require(q.symbol.starts_with("gti_macro_syntax_v2_") &&
          q.symbol.find('\0') == std::string::npos && q.image.size() == 64);
  q.id = r.get();
  q.generation = r.get();
  q.depth = r.get();
  require(q.id && q.generation && q.generation < (Word(1) << 40));
  q.limits = {r.get(), r.get(), r.get(), r.get()};
  auto input = decodeStagedExpansion(r.text());
  require(input.has_value());
  q.input = std::move(*input);
  const auto &used = q.input.storage;
  require(used.nodes && used.nodes <= q.limits.nodes &&
          used.bytes <= q.limits.bytes && used.tokens <= q.limits.tokens &&
          q.input.steps < UINT64_MAX);

  auto grammar = r.get();
  require(grammar == static_cast<Word>(SyntaxCategory::Tokens) ||
          grammar == static_cast<Word>(SyntaxCategory::Source));
  q.grammar = static_cast<SyntaxCategory>(grammar);
  auto literals = r.get();
  require(literals <= maxEdges);
  for (Word i = 0; i < literals; ++i)
    q.literals.push_back(r.text());
  const auto n = r.get();
  require(n <= maxEdges);
  std::set<std::pair<Word, Word>> seen;
  for (Word i = 1; i <= n; ++i) {
    auto id = r.get(), kind = r.get(), arity = r.get(), owner = r.get(),
         block = r.get(), op = r.get();
    require(id == i && owner && owner <= UINT32_MAX && block &&
            block <= UINT32_MAX && op && op <= UINT32_MAX &&
            seen.emplace(owner, op).second &&
            kind < static_cast<Word>(IntrinsicKind::Count));
    const auto k = static_cast<IntrinsicKind>(kind);
    require((syntaxIntrinsic(k) && k < IntrinsicKind::MacroCaller) ||
            intrinsicTerminalFailureOutcome(k));
    require(procedural::serviceSignature(k).arity() == arity);
    q.sites.push_back(
        {static_cast<MirInstructionId>(id), k, static_cast<unsigned>(arity),
         static_cast<HirFunctionInstanceId>(owner),
         static_cast<MirBlockId>(block), static_cast<MirInstructionId>(op)});
  }
  require(r.bytes.empty() && q.encode() == bytes);
  return q;
}
std::string Response::encode(std::string_view binding) const {
  Writer w;
  w.put(protocol);
  w.text(binding);
  w.put(status);
  // Only logical scalar words and the live call chain cross the wire.
  for (unsigned i = 0; i < Trace; i++)
    w.put(packet[i]);
  require(packet[Depth] < maxFrames);
  for (unsigned i = 0; i < 3 * packet[Depth]; ++i)
    w.put(packet[Trace + i]);
  w.put(packet[RequestIdentity]);
  w.put(packet[Generation]);
  w.put(packet[Invocations]);
  w.put(0); // No external observation services admitted by this version.
  w.put(storage.nodes);
  w.put(storage.bytes);
  w.put(storage.tokens);
  w.text(error);
  w.put(edges.size());
  for (auto &e : edges)
    for (auto value :
         {e.site, e.first, e.second, e.third, e.before, e.answer, e.after})
      w.put(value);
  return w.bytes;
}
Response Response::decode(std::string_view bytes, std::string_view binding) {
  require(bytes.size() <= maxBytes);
  Reader r{bytes};
  require(r.get() == protocol && r.text() == binding);
  Response out;
  out.status = r.get();
  auto &p = out.packet;
  for (unsigned i = 0; i < Trace; i++)
    p[i] = r.get();
  require(p[Depth] < maxFrames);
  for (unsigned i = 0; i < 3 * p[Depth]; ++i)
    p[Trace + i] = r.get();
  p[RequestIdentity] = r.get();
  p[Generation] = r.get();
  p[Invocations] = r.get();
  require(r.get() == 0);
  out.storage = {r.get(), r.get(), r.get()};
  out.error = r.text();
  auto count = r.get();
  require(count <= maxEdges && r.bytes.size() == count * 56);
  for (Word i = 0; i < count; ++i)
    out.edges.push_back(
        {r.get(), r.get(), r.get(), r.get(), r.get(), r.get(), r.get()});
  return out;
}

namespace {
// The wire graph is a derivation from the captured input, not an AST.
// Its only leaves are caller-owned token ranges and sealed literal sites.
// No edge can mint spelling, lookup contexts, locations or observations.
struct Graph {
  const Request &q;
  std::shared_ptr<SyntaxBudget> used = std::make_shared<SyntaxBudget>();
  // Scratch identities never enter frontend lookup. Only after the
  // complete graph has checked do we bind them to real fresh contexts.
  std::set<uint32_t> reserved;
  uint32_t nextFresh = UINT32_MAX;
  std::vector<uint32_t> fresh;
  uint32_t allocate() {
    while (reserved.contains(nextFresh))
      --nextFresh;
    require(nextFresh && fresh.size() < maxEdges);
    fresh.push_back(nextFresh--);
    return fresh.back();
  }
  void rebind(SealedSyntaxExpression &sealed, SyntaxArena &caller) {
    if (fresh.empty())
      return;
    std::map<uint32_t, uint32_t> mapped;
    for (auto id : fresh) {
      auto actual = ProceduralTransport::fresh(caller);
      require(actual && reserved.insert(actual).second);
      mapped.emplace(id, actual);
    }
    auto syntax = std::make_shared<SyntaxCapture>(*sealed.syntax);
    for (auto &token : syntax->tokens)
      if (auto it = mapped.find(token.expansion); it != mapped.end())
        token.expansion = it->second;
    Parser parser(syntax);
    auto expression = parser.parseExpression();
    require(expression && !parser.hadError());
    sealed.syntax = std::move(syntax);
    sealed.expression = std::move(expression);
  }
  SyntaxArena arena;
  // Strings are retained in stable storage for the invocation only.
  // Wire references resolve against this deterministic table in both
  // processes. The native callback never exports an address.
  std::deque<std::string> texts;
  std::map<std::string_view, Word, std::less<>> textIDs;
  Word bytes = 0;
  Word intern(std::string text) {
    if (auto it = textIDs.find(text); it != textIDs.end())
      return it->second;
    require(text.size() <= maxBytes - bytes && texts.size() < 2 * maxEdges);
    bytes += text.size();
    texts.push_back(std::move(text));
    auto id = (q.generation << 24) | (Word(15) << 20) | texts.size();
    textIDs.emplace(texts.back(), id);
    return id;
  }
  const std::string &textAt(Word ref) const {
    auto i = ref & 0xfffff;
    require((ref >> 24) == q.generation && ((ref >> 20) & 15) == 15 && i &&
            i <= texts.size());
    return texts[i - 1];
  }
  Word lookup(Word address, Word size) const {
    require(size <= maxBytes && (address || !size));
    auto it = textIDs.find(std::string_view(
        address ? reinterpret_cast<const char *>(address) : "", size));
    require(it != textIDs.end());
    return it->second;
  }
  const ServiceDescriptor &site(Word id) const {
    require(id && id <= q.sites.size() && q.sites[id - 1].id == id);
    return q.sites[id - 1];
  }
  using Node = procedural::SyntaxValue;
  std::vector<Node> nodes;
  std::optional<Diagnostic> diagnostic;
  MirConstantEvaluation failure;
  Word steps = 0, input = 0;
  Graph(const Request &q, std::vector<RelatedDiagnostic> trace = {},
        std::function<bool()> cancel = {})
      : q(q),
        arena(
            q.input.definition, q.input.caller, [this]() { return allocate(); },
            q.limits, std::move(cancel), std::move(trace), used) {
    // Import a previously charged leaf. Subsequent allocations debit the
    // caller's remaining account; neither process gets a second budget.
    reserved.insert(q.input.caller);
    reserved.insert(q.input.definition);
    for (const auto &token : q.input.syntax.tokens)
      reserved.insert(token.expansion);
    for (const auto &text : q.literals)
      intern(text);
    auto tokens = arena.capture(q.input.syntax);
    input = q.grammar == SyntaxCategory::Source
                ? add(procedural::RawSource{tokens})
                : add(tokens);
    *used = q.input.storage;
    arena.exchangeWorkCharge([this](size_t work) { charge(work); });
  }
  Word add(Node node) {
    require(nodes.size() < maxEdges + 1);
    nodes.push_back(node);
    return (q.generation << 24) | (Word(node.index() + 1) << 20) | nodes.size();
  }

  const Node &nodeAt(Word ref) const {
    auto i = ref & 0xfffff;
    require((ref >> 24) == q.generation && i && i <= nodes.size());
    const auto &node = nodes[i - 1];
    require(((ref >> 20) & 15) == node.index() + 1);
    return node;
  }
  template <class T> T get(Word ref) const {
    auto &node = nodeAt(ref);
    require(std::holds_alternative<T>(node));
    return std::get<T>(node);
  }
  bool debit(Word work) {
    if (work > q.input.steps - steps)
      return false;
    steps += work;
    return true;
  }
  void charge(Word work) {
    if (!debit(work))
      throw SyntaxLimitError(&CompileLimits::constexprSteps,
                             "Procedural constexpr-steps limit exceeded.");
  }
  Word apply(const Edge &e) {

    const auto *i = &site(e.site);
    require((i->arity || !e.first) && (i->arity > 1 || !e.second) &&
            (i->arity > 2 || !e.third));
    // Authenticate references before evaluating even a refused work charge.
    const auto sig = procedural::serviceSignature(i->kind);
    const std::array words{e.first, e.second, e.third};
    std::array<procedural::Argument, 3> args{};
    for (unsigned n = 0; n < i->arity; ++n) {
      auto slot = sig.parameters[n];
      if (slot == procedural::Slot::Index)
        args[n].index = words[n];
      else if (slot == procedural::Slot::Text) {
        args[n].text = &textAt(words[n]);
      } else {
        args[n].handle = nodeAt(words[n]);
        require(args[n].handle.index() == static_cast<unsigned>(slot));
      }
    }
    if (intrinsicTerminalFailureOutcome(i->kind)) {
      failure.failure = ConstantEvaluationFailure::Panicked;
      failure.detail = procedural::terminalMessage(
          i->kind,
          args[0].text ? std::string_view(*args[0].text) : std::string_view{});
      return 0;
    }
    for (unsigned n = 0; n < i->arity; ++n)
      if (!debit(1))
        throw SyntaxError("Invalid procedural intrinsic argument type.");
    procedural::Services services{arena,
                                  [this](size_t work) { return debit(work); },
                                  diagnostic, nullptr};
    auto result = services.invoke(i->kind, std::span(args).first(i->arity));
    if (result.failure != ConstantEvaluationFailure::None) {
      failure.failure = result.failure;
      return 0;
    }
    if (auto *node = std::get_if<Node>(&result.value)) {
      require(node->index() == static_cast<unsigned>(sig.result));
      return add(std::move(*node));
    }
    if (sig.result == procedural::Slot::Boolean)
      return std::get<bool>(result.value);
    if (sig.result == procedural::Slot::Text)
      return intern(std::get<std::string>(std::move(result.value)));
    require(sig.result == procedural::Slot::Index);
    return std::get<uint64_t>(result.value);
  }
  Edge derive(Word site, Word a, Word b, Word c, Word before) {
    require(before > steps && before <= q.input.steps &&
            failure.failure == ConstantEvaluationFailure::None);
    steps = before;
    Edge e{site, a, b, c, before, 0, 0};
    try {
      e.answer = apply(e);
    } catch (const SyntaxLimitError &err) {
      failure.failure = ConstantEvaluationFailure::ResourceLimit;
      failure.exhaustedLimit = err.limit;
      failure.detail = err.what();
    } catch (const SyntaxError &err) {
      failure.failure = ConstantEvaluationFailure::InvalidOperands;
      failure.detail = err.what();
    }
    e.after = steps;
    return e;
  }
};
struct Invocation {
  Graph &graph;
  Response &out;
  bool invalid = false;
  static thread_local Invocation *active;
  static uint32_t dispatch(uint64_t *p, uint64_t size) noexcept {
    auto *s = active;
    if (!s || s->out.packet.data() != p || size != SyntaxWords)
      return Invalid;
    try {
      auto &g = s->graph;
      auto &edges = s->out.edges;
      require(p[Version] == macro_abi::syntaxVersion &&
              p[RequestIdentity] == g.q.id && p[Generation] == g.q.generation &&
              p[Depth] < p[DepthLimit] && p[Depth] < maxFrames &&
              edges.size() < maxEdges);
      const auto &site = g.site(p[ServiceSite]);
      auto sig = procedural::serviceSignature(site.kind);
      for (unsigned i = 0; i < site.arity; ++i)
        if (sig.parameters[i] == procedural::Slot::Text)
          p[First + i] = g.lookup(p[First + i], p[TextSize]);
      auto e =
          g.derive(p[ServiceSite], p[First], p[Second], p[Third], p[Steps]);
      edges.push_back(e);
      p[Steps] = e.after;
      p[Answer] = e.answer;
      if (g.failure.failure != ConstantEvaluationFailure::None) {
        p[Failure] = static_cast<Word>(g.failure.failure);
        s->out.error = g.failure.detail;
        return Failed;
      }
      if (sig.result == procedural::Slot::Text) {
        const auto &answer = g.textAt(e.answer);
        p[Answer] = reinterpret_cast<uintptr_t>(answer.data());
        p[TextSize] = answer.size();
      }
      return Success;
    } catch (...) {
      s->invalid = true;
      return Invalid;
    }
  }
};
thread_local Invocation *Invocation::active = nullptr;
} // namespace
Response execute(const Request &q, Entry entry) {
  Graph graph(q);
  Response out;
  auto &p = out.packet;
  p[Version] = macro_abi::syntaxVersion;
  p[Input] = graph.input;
  p[StepLimit] = q.input.steps;
  p[DepthLimit] = q.depth;
  p[RequestIdentity] = q.id;
  p[Generation] = q.generation;
  p[Callback] =
      reinterpret_cast<uintptr_t>(static_cast<Service>(&Invocation::dispatch));
  Invocation ctx{graph, out};
  require(!Invocation::active && entry);
  Invocation::active = &ctx;
  out.status = entry(p.data(), p.size());
  Invocation::active = nullptr;
  require(!ctx.invalid);
  if (out.status == Success)
    (void)graph.arena.seal(graph.get<SyntaxExpression>(p[Result]));
  out.storage = *graph.used;
  return out;
}
MirProceduralEvaluation validate(const ProceduralLowering &plan,
                                 MirProceduralRequest &r, const Request &q,
                                 const Response &out) {
  const auto &p = out.packet;
  require(plan.unit().grammar() == q.grammar && plan.literals() == q.literals &&
          std::ranges::equal(plan.services(), q.sites));
  require(plan.isMacro() && plan.symbol() == q.symbol && q.id && q.generation &&
          q.generation < (Word(1) << 40) && q.input.steps < UINT64_MAX);
  require((out.status == Success || out.status == Failed) &&
          p[Version] == macro_abi::syntaxVersion && p[Invocations] == 1 &&
          p[RequestIdentity] == q.id && p[Generation] == q.generation &&
          p[StepLimit] == q.input.steps && p[DepthLimit] == q.depth &&
          p[Depth] < maxFrames && p[Steps] <= q.input.steps + 1 &&
          p[Depth] <= q.depth && out.edges.size() <= maxEdges);
  if (r.cancelled && r.cancelled())
    throw SyntaxError("Syntax request cancelled.");
  // Validate backwards references, syntax work and failure ordering in
  // scratch storage. Only caller data can supply bindings and source maps.
  Graph graph(q, ProceduralTransport::trace(r.arena), r.cancelled);
  require(graph.input == p[Input]);
  for (auto &e : out.edges)
    require(graph.derive(e.site, e.first, e.second, e.third, e.before) == e);
  require(sameBudget(*graph.used, out.storage) && graph.steps <= p[Steps] &&
          out.error == graph.failure.detail);
  MirProceduralEvaluation result;
  if (graph.failure.failure != ConstantEvaluationFailure::None) {
    require(out.status == Failed && graph.steps == p[Steps] &&
            p[Failure] == static_cast<Word>(graph.failure.failure) &&
            !p[Result] && p[Depth] < q.depth && !p[Owner] && !p[Block] &&
            !p[Instruction] && !p[Site] && !p[Detail]);
    // Syntax exceptions are caught at the originating call by the
    // interpreter. Recover that exact verified site, including the block,
    // never a source coordinate supplied by the child.
    result.execution = graph.failure;
    auto &origin = result.execution;

    auto &site = graph.site(out.edges.back().site);
    origin.function = site.owner;
    origin.body = {MirBodyKind::Function, site.owner};
    origin.instruction = site.instruction;
    origin.block = site.block;
    validateProceduralCallers(plan, p, origin);
    result.diagnostic = std::move(graph.diagnostic);
  } else if (out.status == Success) {
    require(!p[Failure] && !p[Depth] && !p[Owner] && !p[Block] &&
            !p[Instruction] && !p[Site] && !p[Detail] &&
            p[Steps] <= q.input.steps && graph.steps < p[Steps] && q.depth);
    result.expression =
        graph.arena.seal(graph.get<SyntaxExpression>(p[Result]));
    result.execution.voidResult = true;
  } else {
    result.execution = decodeProceduralFailure(plan, p);
  }
  result.execution.steps = p[Steps];
  if (r.cancelled && r.cancelled())
    throw SyntaxError("Syntax request cancelled.");
  if (result.expression)
    graph.rebind(*result.expression, r.arena);
  ProceduralTransport::publish(r, q.input, out.storage);
  return result;
}
} // namespace lang::driver::worker
