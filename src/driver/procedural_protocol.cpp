#include "procedural_protocol.h"
#include "../compiler/procedural_services.h"
#include "sha256.h"
#include <algorithm>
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
  w.put(macro_abi::version);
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
  w.put(sites.size());
  for (auto &s : sites) {
    w.put(s.id);
    w.put(static_cast<Word>(s.kind));
    w.put(s.arity);
    w.put(s.messageId);
    w.text(s.message);
  }
  return w.bytes;
}
Request Request::decode(std::string_view bytes) {
  require(bytes.size() <= maxBytes);
  Reader r{bytes};
  require(r.get() == protocol && r.get() == macro_abi::version &&
          r.text() == host());
  Request q{};
  q.symbol = r.text();
  q.image = r.text();
  require(q.symbol.starts_with("gti_macro_syntax_v1_") &&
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
  const auto n = r.get();
  require(n <= maxEdges);
  std::set<Word> seen;
  for (Word i = 0; i < n; i++) {
    auto id = r.get(), kind = r.get(), arity = r.get(), msg = r.get();
    require(id && seen.insert(id).second && id <= UINT32_MAX &&
            kind <= UINT32_MAX && arity > 0 && arity <= 3 && msg <= UINT32_MAX);
    q.sites.push_back({static_cast<MirInstructionId>(id),
                       static_cast<IntrinsicKind>(kind),
                       static_cast<unsigned>(arity),
                       static_cast<MirInstructionId>(msg), r.text()});
  }
  for (const auto &s : q.sites) {

    require(syntaxIntrinsic(s.kind) &&
            procedural::signature(s.kind).arity() == s.arity);
    if (s.kind == IntrinsicKind::SyntaxFail) {
      require(s.messageId);
      continue;
    }
    require(s.kind == IntrinsicKind::SyntaxSize ||
            s.kind == IntrinsicKind::SyntaxParse ||
            s.kind == IntrinsicKind::SyntaxSlice ||
            s.kind == IntrinsicKind::SyntaxSpan);
    require(!s.messageId && s.message.empty());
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
  SyntaxArena arena;
  using Node = procedural::SyntaxValue;
  std::vector<Node> nodes;
  std::optional<Diagnostic> diagnostic;
  MirConstantEvaluation failure;
  Word steps = 0, input = 0;
  Graph(const Request &q, std::vector<RelatedDiagnostic> trace = {},
        std::function<bool()> cancel = {})
      : q(q), arena(
                  q.input.definition, q.input.caller,
                  []() -> uint32_t {
                    throw std::logic_error("unexpected binding service");
                  },
                  q.limits, std::move(cancel), std::move(trace), used) {
    // Import a previously charged leaf. Subsequent allocations debit the
    // caller's remaining account; neither process gets a second budget.
    input = add(arena.capture(q.input.syntax));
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
    auto i = std::find_if(q.sites.begin(), q.sites.end(),
                          [&](auto &s) { return s.id == e.site; });
    require(i != q.sites.end() && (i->arity > 1 || !e.second) &&
            (i->arity > 2 || !e.third));

    // Authenticate references before evaluating even a refused work charge.
    const auto sig = procedural::signature(i->kind);
    const std::array words{e.first, e.second, e.third};
    std::array<procedural::Argument, 3> args{};
    for (unsigned n = 0; n < i->arity; ++n) {
      auto slot = sig.parameters[n];
      if (slot == procedural::Slot::Index)
        args[n].index = words[n];
      else if (slot == procedural::Slot::Text) {
        require(i->messageId && words[n] == i->messageId);
        args[n].text = &i->message;
      } else {
        args[n].handle = nodeAt(words[n]);
        require(args[n].handle.index() == static_cast<unsigned>(slot));
      }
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
      require(p[Version] == macro_abi::version &&
              p[RequestIdentity] == g.q.id && p[Generation] == g.q.generation &&
              p[Depth] == 0 && edges.size() < maxEdges);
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
  p[Version] = macro_abi::version;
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
  require(plan.isMacro() && plan.symbol() == q.symbol && q.id && q.generation &&
          q.generation < (Word(1) << 40) && q.input.steps < UINT64_MAX);
  require((out.status == Success || out.status == Failed) &&
          p[Version] == macro_abi::version && p[Invocations] == 1 &&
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
            !p[Result] && !p[Depth] && !p[Owner] && !p[Block] &&
            !p[Instruction] && !p[Site] && !p[Detail]);
    // Syntax exceptions are caught at the originating call by the
    // interpreter. Recover that exact verified site, including the block,
    // never a source coordinate supplied by the child.
    result.execution = graph.failure;
    auto &origin = result.execution;
    origin.function = plan.root();
    origin.body = {MirBodyKind::Function, plan.root()};
    const auto &body = plan.mir().findFunctionInstance(plan.root())->body;
    for (const auto &block : body.blocks)
      for (const auto &op : block.instructions)
        if (op.id == out.edges.back().site &&
            op.intrinsic != IntrinsicKind::None) {
          require(!origin.instruction);
          origin.instruction = op.id;
          origin.block = block.id;
        }
    require(origin.instruction);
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
  ProceduralTransport::publish(r, q.input, out.storage);
  return result;
}
} // namespace lang::driver::worker
