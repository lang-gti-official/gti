#include "procedural_protocol.h"
#include "../compiler/procedural_services.h"
#include "gti/parser.h"
#include "sha256.h"
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <variant>
#if defined(__APPLE__) || defined(__linux__)
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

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
void require(bool ok, std::source_location at) {
  if (!ok)
    throw std::runtime_error(
        "invalid procedural worker contract (" +
        (std::filesystem::path(at.file_name()).parent_path().filename() /
         std::filesystem::path(at.file_name()).filename())
            .generic_string() +
        ":" + std::to_string(at.line()) + ")");
}
void requireServedHost(const Response &out) {
  if (out.status != Invalid)
    return;
  // One of the engine's own limits, or memory the system refused: no result,
  // and no fault of the image or the worker.
  if (out.error.starts_with(nativeLimitResponse) && out.edges.empty())
    throw ProceduralHostUnavailable(
        out.error.substr(nativeLimitResponse.size()));
  require(out.error.starts_with(invalidHostResponse) && out.edges.empty());
  throw std::runtime_error(out.error);
}
namespace {
bool validationMode = false;
}
void validateServices() { validationMode = true; }
bool validatingServices() {
  const char *validation = std::getenv("GTI_COMPILER_VALIDATION");
  return validationMode || (validation && *validation);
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
// A saved expansion is an encoded Response. The structured bindings here and
// in Response::encode and decode make a new field fail to compile until it is
// written and read.
void writeEdge(Writer &w, const Edge &e) {
  const auto &[site, first, second, third, before, answer, after, bytes] = e;
  for (auto v : {site, first, second, third, before, answer, after})
    w.put(v);
  w.text(bytes);
}
Edge readEdge(Reader &r) {
  Edge e{};
  auto &[site, first, second, third, before, answer, after, bytes] = e;
  for (auto *v : {&site, &first, &second, &third, &before, &answer, &after})
    *v = r.get();
  bytes = r.text();
  return e;
}
void writeBudget(Writer &w, const SyntaxBudget &budget) {
  const auto &[nodes, bytes, tokens] = budget;
  for (auto v : {nodes, bytes, tokens})
    w.put(v);
}
SyntaxBudget readBudget(Reader &r) {
  SyntaxBudget budget;
  auto &[nodes, bytes, tokens] = budget;
  for (auto *v : {&nodes, &bytes, &tokens})
    *v = r.get();
  return budget;
}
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
  w.put(scratch);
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
  require(q.symbol.starts_with("gti_macro_syntax_v" +
                               std::to_string(macro_abi::syntaxVersion) +
                               "_") &&
          q.symbol.find('\0') == std::string::npos && q.image.size() == 64);
  q.id = r.get();
  q.generation = r.get();
  q.depth = r.get();
  require(q.depth <= maxSyntaxDepth());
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
    require(syntaxIntrinsic(k) || intrinsicTerminalFailureOutcome(k) ||
            k == IntrinsicKind::TextViewNarrow ||
            k == IntrinsicKind::TextViewFromAddress);
    require(procedural::serviceSignature(k).arity() == arity);
    q.sites.push_back(
        {static_cast<MirInstructionId>(id), k, static_cast<unsigned>(arity),
         static_cast<HirFunctionInstanceId>(owner),
         static_cast<MirBlockId>(block), static_cast<MirInstructionId>(op)});
  }
  q.scratch = r.get();
  require(q.scratch == 0 || (q.scratch > macro_abi::stackScratchWords &&
                             q.scratch <= macro_abi::maxScratchWords));
  require(r.bytes.empty() && q.encode() == bytes);
  return q;
}
std::string Response::encode(std::string_view binding) const {
  const auto &[status, observations, receipt, packet, storage, edges, error,
               peakDepth] = *this;
  Writer w;
  w.put(protocol);
  w.text(binding);
  require(packet.size() >= SyntaxWords &&
          packet[DepthLimit] <= maxSyntaxDepth() &&
          packet.size() == syntaxWords(packet[DepthLimit]) &&
          packet[Depth] <= packet[DepthLimit]);
  w.put(status);
  // Only logical scalar words and the live call chain cross the wire.
  for (unsigned i = 0; i < Trace; i++)
    w.put(packet[i]);
  for (unsigned i = 0; i < 3 * packet[Depth]; ++i)
    w.put(packet[SyntaxWords + i]);
  w.put(packet[RequestIdentity]);
  w.put(packet[Generation]);
  w.put(packet[Invocations]);
  w.put(observations);
  w.put(packet[NativeLayout]);
  w.text(receipt);
  writeBudget(w, storage);
  w.text(error);
  require(status == Success ? peakDepth && peakDepth <= packet[DepthLimit]
                            : !peakDepth);
  w.put(peakDepth);
  w.put(edges.size());
  for (const auto &e : edges)
    writeEdge(w, e);
  return w.bytes;
}
Response Response::decode(std::string_view bytes, std::string_view binding) {
  require(bytes.size() <= maxBytes);
  Reader r{bytes};
  require(r.get() == protocol && r.text() == binding);
  Response out;
  auto &[status, observations, receipt, p, storage, edges, error, peakDepth] =
      out;
  status = r.get();
  for (unsigned i = 0; i < Trace; i++)
    p[i] = r.get();
  require(p[DepthLimit] <= maxSyntaxDepth() && p[Depth] <= p[DepthLimit]);
  p.resize(syntaxWords(p[DepthLimit]));
  for (unsigned i = 0; i < 3 * p[Depth]; ++i)
    p[SyntaxWords + i] = r.get();
  p[RequestIdentity] = r.get();
  p[Generation] = r.get();
  p[Invocations] = r.get();
  observations = r.get();
  p[NativeLayout] = r.get();
  receipt = r.text();
  require(observations <= MacroInputAccess::observationLimit &&
          (receipt.size() == 64 || (!observations && receipt.empty())));
  storage = readBudget(r);
  error = r.text();
  peakDepth = r.get();
  require(status == Success ? peakDepth && peakDepth <= p[DepthLimit]
                            : !peakDepth);
  auto count = r.get();
  require(count <= maxEdges && r.bytes.size() >= count * 64);
  for (Word i = 0; i < count; ++i)
    edges.push_back(readEdge(r));
  require(r.bytes.empty());
  return out;
}

namespace {
// A request that would pass a native limit, or whose memory the system
// refused. dispatch() ends the request with its text.
struct NativeLimit : std::runtime_error {
  using std::runtime_error::runtime_error;
};
// The derivation a request sends its compiler: so many service calls, and so
// many bytes for them and the text they carry. One frame holds it with the
// packet (maxBytes).
void withinDerivation(bool fits, std::string_view what, Word needed,
                      Word limit) {
  if (!fits)
    throw NativeLimit("its calls of std.syntax, std.macro and text services " +
                      std::string(what) + " " + std::to_string(needed) +
                      "; the native engine allows at most " +
                      std::to_string(limit));
}
constexpr Word maxDerivation = maxBytes - (Word{1} << 20);
// The different texts of a request: the literals of its image (maxBytes), the
// files it read (MacroInputSnapshot::compilationLimit), slices and decoded
// strings of its syntax (at most syntax-bytes each) and the texts it sends
// (maxDerivation). Together they stay below this.
constexpr Word maxTexts = Word{256} << 20;
static_assert(MacroInputSnapshot::compilationLimit <= maxTexts / 4);
// The wire graph is a derivation from the captured input, not an AST.
// Leaves are caller-owned token ranges, sealed literal sites and byte
// strings produced at checked text construction sites. Bytes do not
// confer spans, bindings or syntax identities.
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
    require(text.size() <= maxTexts - bytes && texts.size() < 2 * maxEdges);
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
  MacroInputAccess *inputs = nullptr;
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
    if (i->kind == IntrinsicKind::TextViewFromAddress) {
      // A native byte string is data, never a typed syntax handle. Validate
      // the same bulk debit before accepting a complete bounded payload.
      using F = ConstantEvaluationFailure;
      if (e.first > INT64_MAX) {
        require(!e.second && e.bytes.empty());
        failure.failure = F::InvalidOperands;
        return 0;
      }
      if (!debit(e.first)) {
        require(!e.second && e.bytes.empty());
        throw SyntaxLimitError(&CompileLimits::constexprSteps,
                               "Constant MIR execution-step limit exceeded.");
      }
      if (e.second) {
        require(e.first && e.bytes.empty() &&
                (e.second == Word(F::InvalidOperands) ||
                 e.second == Word(F::NonConstantReference)));
        failure.failure = static_cast<F>(e.second);
        if (failure.failure == F::NonConstantReference)
          failure.detail = procedural::outsideProfile;
        return 0;
      }
      require(e.first == e.bytes.size() &&
              e.first <= MirConstantLimits{}.heapUnits);
      return intern(e.bytes);
    }
    require(e.bytes.empty());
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
    if (i->kind == IntrinsicKind::TextViewNarrow) {
      auto &value = *args[0].text;
      auto offset = args[1].index, count = args[2].index;
      if (offset > value.size() || count > value.size() - offset) {
        failure.failure = ConstantEvaluationFailure::InvalidOperands;
        return 0;
      }
      // Narrowing changes a view's range over its immutable bytes, so, as
      // in the interpreter, only the ordinary instruction charge applies:
      // no step is charged per byte of the result.
      return intern(value.substr(offset, count));
    }
    if (intrinsicTerminalFailureOutcome(i->kind)) {
      failure.failure = ConstantEvaluationFailure::Panicked;
      failure.detail = procedural::terminalMessage(
          i->kind,
          args[0].text ? std::string_view(*args[0].text) : std::string_view{});
      return 0;
    }
    // The evaluator charges each argument's check; a step limit reached
    // there is the step limit, as it is in the evaluator.
    for (unsigned n = 0; n < i->arity; ++n)
      if (!debit(1))
        throw SyntaxLimitError(&CompileLimits::constexprSteps,
                               "Procedural constexpr-steps limit exceeded.");
    procedural::Services services{
        arena, [this](size_t work) { return debit(work); }, diagnostic, inputs};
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
  Edge derive(Word site, Word a, Word b, Word c, Word before,
              std::string bytes = {}) {
    require(before > steps && before <= q.input.steps &&
            failure.failure == ConstantEvaluationFailure::None);
    steps = before;
    Edge e{site, a, b, c, before, 0, 0, std::move(bytes)};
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
bool external(const Graph &g, Word site) {
  return procedural::requiresSnapshot(g.site(site).kind);
}
using File = std::shared_ptr<const procedural::MacroFileValue>;

[[noreturn]] void memoryRefused(Word bytes) {
  throw NativeLimit("the system refused " + std::to_string(bytes) +
                    " bytes of memory for the macro's objects");
}
// Zeroed words from the system. Large blocks cost memory only where touched.
class Words {
  struct Free {
    void operator()(Word *words) const { std::free(words); }
  };
  std::unique_ptr<Word, Free> words;
  Word count = 0;

public:
  Words() = default;
  explicit Words(Word count)
      : words(static_cast<Word *>(std::calloc(count, sizeof(Word)))),
        count(count) {
    if (!words)
      memoryRefused(count * sizeof(Word));
  }
  Words(Words &&other) noexcept
      : words(std::move(other.words)), count(std::exchange(other.count, 0)) {}
  Words &operator=(Words &&other) noexcept {
    words = std::move(other.words);
    count = std::exchange(other.count, 0);
    return *this;
  }
  bool empty() const { return !count; }
  Word size() const { return count; }
  Word *data() const { return words.get(); }
};
// The storage of one owned object. Its addresses belong to the object until
// the request ends: a later object never has the address of a retired one,
// so a pointer kept past its owner names nothing else. A small object keeps
// its memory as well. A large one is its own mapping, and retiring it gives
// the memory back while the mapping stays, inaccessible.
class OwnerStorage {
  Words small;
  Word base = 0, bytes = 0, mapped = 0;

public:
  explicit OwnerStorage(Word words) : bytes(words * sizeof(Word)) {
#if defined(__APPLE__) || defined(__linux__)
    // Validation maps every object, so any access to a retired one faults.
    if (bytes >= (validatingServices() ? 1 : largeObject)) {
      const auto page = static_cast<Word>(sysconf(_SC_PAGESIZE));
      mapped = (bytes + page - 1) / page * page;
      void *at = mmap(nullptr, mapped, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
      if (at == MAP_FAILED)
        memoryRefused(mapped);
      base = reinterpret_cast<uintptr_t>(at);
      return;
    }
#endif
    small = Words(words);
    base = reinterpret_cast<uintptr_t>(small.data());
  }
  OwnerStorage(OwnerStorage &&other) noexcept
      : small(std::move(other.small)), base(std::exchange(other.base, 0)),
        bytes(std::exchange(other.bytes, 0)),
        mapped(std::exchange(other.mapped, 0)) {}
  OwnerStorage &operator=(OwnerStorage &&) = delete;
  ~OwnerStorage() {
#if defined(__APPLE__) || defined(__linux__)
    if (mapped)
      munmap(reinterpret_cast<void *>(base), mapped);
#endif
  }
  Word address() const { return base; }
  Word size() const { return bytes; }
  void retire() {
#if defined(__APPLE__) || defined(__linux__)
    // Replacing the mapping in place leaves no moment in which another
    // allocation could take the range.
    if (mapped && mmap(reinterpret_cast<void *>(base), mapped, PROT_NONE,
                       MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1,
                       0) == MAP_FAILED)
      memoryRefused(mapped);
#endif
  }
  static constexpr Word largeObject = Word{64} << 10;
};

// Raw values in native GTI code are opaque, invocation-local designators.
// Only compiler-generated address-of can register a frame cell. A storage
// service cannot read, write or export its bytes. Native code accesses them
// through Places after resolving the same live, typed cell.
struct RequestStorage {
  // The upper word is zero for frame designators and a one-based
  // allocation serial otherwise. Offsets are in target elements. No
  // target byte count is ever used as a host allocation size.
  // Only live aggregate slots allocate native backing. The target layout
  // determines element counts. The host layout determines copy width.
  struct Slot {
    Word scalar = 0;
    Words record{};
    uintptr_t address() {
      return reinterpret_cast<uintptr_t>(record.empty() ? &scalar
                                                        : record.data());
    }
  };
  // The native bytes of the live objects: owned objects, the records of
  // constant allocations and the constants' copies. An object's bytes come
  // back when it ends. The tables of element pointers and erased references
  // count as well, until the request ends. The evaluator's own bounds
  // (MirConstantLimits) count allocations and value nodes and are checked
  // first; this one is the engine's own (macro_abi::memoryLimit).
  Word nativeBytes = 0;
  // What the host keeps for a pointer to an array's element, about.
  static constexpr Word pointerBytes = 96;
  void take(Word bytes) {
    if (bytes > memoryLimit - nativeBytes)
      throw NativeLimit("its live objects and pointers need " +
                        std::to_string(nativeBytes + bytes) +
                        " bytes; the native engine allows at most " +
                        std::to_string(memoryLimit));
    nativeBytes += bytes;
  }
  // The request's copies of constants whose values hold addresses
  // (HolderCopy), with their read tables, kept until the request ends.
  struct Holder {
    Word base, size;
    const Word *table;
  };
  std::vector<Holder> holders;
  std::vector<std::unique_ptr<std::byte[]>> holderMemory;
  struct Owned {
    OwnerStorage data;
    Word units, nodes;
  };
  std::map<Word, Owned> owners;
  struct Region {
    Word bytes, alignment;
    Word element = 0;
    std::vector<std::optional<Slot>> slots{};
    std::vector<Word> epochs{};
  };
  static constexpr Word stride = Word(1) << 32;
  static Word offset(Word id) { return id % stride; }
  std::map<Word, Region> regions;
  // An address taken through a borrow still designates the same region
  // slot. These keys are worker-local and retired with the live object.
  struct Borrowed {
    Word path, epoch;
  };
  std::map<Word, Borrowed> borrowed;
  // Intern immutable paths by parent and aggregate width. Even deeply
  // nested mutable loans share all common prefixes within this request.
  std::map<std::pair<Word, Word>, Word> indexes;
  std::vector<std::pair<Word, Word>> paths{{0, 0}};
  // A payload node a borrow formed (Storage::Project with aux): the
  // node's path length and, by address, the byte size of each enum whose
  // variant a borrow selected there. Two live enums under one node never
  // overlap, so a borrow drops the entries its enum overlaps.
  struct PayloadNode {
    Word length = 0;
    std::map<Word, Word> enums;
  };
  std::map<Word, PayloadNode> payloadNodes;
  Word payloadEntries = 0;
  // An address formed below a payload node selects that variant: the
  // evaluator's path checks it wherever the address is used, after
  // projecting down to the node (MirConstantEvaluator::project).
  struct Guard {
    Word tag, variant, length;
    bool operator==(const Guard &) const = default;
  };
  std::map<Word, std::vector<Guard>> guards;
  // The variants an address formed with this path at this address
  // selects, outermost first; nullopt when a payload node's enum is not
  // known to hold the address.
  std::optional<std::vector<Guard>> guardsFor(Word path, Word address) {
    std::vector<Guard> found;
    if (payloadNodes.empty())
      return found;
    for (auto node = path / stride; node; node = paths.at(node).first) {
      const auto it = payloadNodes.find(node);
      if (it == payloadNodes.end())
        continue;
      auto e = it->second.enums.upper_bound(address);
      if (e == it->second.enums.begin())
        return std::nullopt;
      --e;
      if (address - e->first >= e->second)
        return std::nullopt;
      const Word selector = paths.at(node).second >> 32;
      found.push_back(
          {e->first, ((selector - 1) >> 16) - 1, it->second.length});
    }
    std::ranges::sort(found, {}, &Guard::length);
    return found;
  }
  // Each borrowed reference carries the generation of its referent.
  // Projection paths retain this node when the reference crosses a helper.
  std::map<Word, Borrowed> borrowedPaths;
  // An erased immutable borrow preserves its ordered path and exact
  // type witness through argument, return and stored-reference lanes.
  // The low word continues to count projections. No pointer is serialized.
  struct Erased {
    Word path, tag, nodes;
  };
  std::vector<Erased> erased;
  static constexpr Word erasedTag = Word{1} << 63;
  Word allocations = 0, units = 0;
  const MirConstantLimits limits{};
  bool ownerObject(Word address) {
    auto it = owners.find(address);
    return it != owners.end() && it->second.units;
  }
  // The live heap object whose storage holds address, as (object address,
  // byte size): a unique owner's object or an occupied region slot. A part
  // of a heap object belongs to that object, however its address was
  // formed: through a reference, or from a method's receiver.
  // The live unique owner's object containing an address: its base and
  // byte size.
  std::optional<std::pair<Word, Word>> ownerHolding(Word address) {
    if (auto it = owners.upper_bound(address); it != owners.begin()) {
      --it;
      const Word bytes = it->second.data.size();
      if (it->second.units && address - it->first < bytes)
        return std::pair{it->first, bytes};
    }
    return std::nullopt;
  }
  // Every occupied region slot by its object's native address. A slot is
  // filled and emptied only through filled() and vacated(), which also
  // advance its epoch, so the index and the epochs cannot disagree.
  std::map<Word, Word> slotAt;
  static Word slotBytes(Slot &slot) {
    return slot.record.empty() ? sizeof(Word)
                               : slot.record.size() * sizeof(Word);
  }
  void filled(Region &r, Word id) {
    // An opaque element's slot is never filled (macro_abi::opaqueTag): a
    // lowering that tried would otherwise give its contents a meaning.
    require(!macro_abi::opaqueElement(r.element));
    ++r.epochs[offset(id)];
    auto &slot = *r.slots[offset(id)];
    slotAt[slot.address()] = id;
    // Its memory may have held another slot's object.
    forgetWholes(slot.address(), slotBytes(slot));
  }
  void vacated(Region &r, Word id) {
    ++r.epochs[offset(id)];
    auto &slot = *r.slots[offset(id)];
    slotAt.erase(slot.address());
    forgetWholes(slot.address(), slotBytes(slot));
  }
  // The occupied slot whose object contains an address.
  std::optional<Word> slotHolding(Word address) {
    auto it = slotAt.upper_bound(address);
    if (it == slotAt.begin())
      return std::nullopt;
    --it;
    auto &slot = region(it->second)->slots[offset(it->second)];
    if (address - it->first >= slotBytes(*slot))
      return std::nullopt;
    return it->second;
  }
  Region *region(Word id) {
    auto it = regions.find(id / stride);
    return it == regions.end() ? nullptr : &it->second;
  }
  // One registered object per local or static: a frame activation's
  // binding, or a static symbol (RootToken), never an address. A record
  // and its first field share an address, and empty objects may share one.
  // As in the evaluator, lifetime and generation belong to the root: every
  // designator (cell) names part of one root and the generation it
  // observed when formed.
  struct Root {
    Word depth, token, base, size;
    bool live = true;
    Word generation = 0;
    // Byte ranges [first, second) moved out in this generation.
    std::vector<std::pair<Word, Word>> moved;
    // A region slot's object: its designator and the slot epoch the root's
    // generation follows (follow()).
    Word slot = 0, epoch = 0;
  };
  std::map<Word, Root> roots;
  // Roots of owned objects their owner destroyed: kept only so pointers
  // into them still compare by allocation. Never accessed, never scanned.
  std::set<Word> retired;
  // Each region slot's root, by slot designator.
  std::map<Word, Word> slotRoots;
  // Whether [address, address + size) overlaps a moved part of the root,
  // or, with `enclosing`, lies strictly inside one.
  bool movedOver(const Root &root, Word address, Word size,
                 bool enclosing = false) {
    size = std::max<Word>(size, 1);
    return std::ranges::any_of(root.moved, [&](const auto &range) {
      return enclosing
                 ? range.first <= address && address + size <= range.second &&
                       range.second - range.first > size
                 : address < range.second && range.first < address + size;
    });
  }
  // Whether a moved part of the root contains all of [address, address +
  // size): a moved part enclosing the place, or the place itself.
  bool coveredBy(const Root &root, Word address, Word size) {
    return std::ranges::any_of(root.moved, [&](const auto &range) {
      return range.first <= address && address + size <= range.second;
    });
  }
  void restore(Root &root, Word address, Word size) {
    std::erase_if(root.moved, [&](const auto &range) {
      return address <= range.first && range.second <= address + size;
    });
  }
  // (depth, token, address): the address only for a root formed without
  // a token, such as a parameter pack element or an unregistered receiver.
  std::map<std::tuple<Word, Word, Word>, Word> rootIds;
  Word rootSerial = 0;
  // Region slot roots are numbered from slotRootIds, after every other
  // root, so scans of registered objects (Storage::CheckValue) stop before
  // them: a slot's lifetime is checked through its designators.
  static constexpr Word slotRootIds = stride / 2;
  Word slotRootSerial = 0;
  struct Cell {
    Word depth, root, address, type, length;
    bool immutable = false;
    Word count = 0, width = 0, generation = 0;
    // Formed inside a larger captured local (an element or a field): the
    // evaluator keeps one lifetime for the whole object.
    bool interior = false;
    // In a region slot's object: the object's address when formed, so the
    // designator names its place in the slot, whatever object fills it.
    Word origin = 0;
  };
  // Fixed arrays retain the full logical index, separately from their
  // cell identity. Only a successful resolve forms a native address.
  static constexpr Word arrayTag = Word{1} << 63;
  struct Element {
    Word cell, index;
  };
  std::vector<Element> elements;
  std::map<std::pair<Word, Word>, Word> elementIds;
  Word designate(Word cell, Word index, Word limit) {
    const auto [it, added] = elementIds.try_emplace(std::pair{cell, index},
                                                    arrayTag | elements.size());
    if (added) {
      require(elements.size() < limit);
      take(pointerBytes);
      elements.push_back({cell, index});
    }
    return it->second;
  }
  // Addresses formed through a reference before the array's elements were
  // designated, adopted as those elements once they are (adopt).
  std::map<Word, Element> adopted;
  // A plain address at an array's element (the array did not project when
  // it was formed): the array cell, the index and the array's shape, so
  // forming it again (&*q) projects that array as the evaluator's AddressOf
  // does, and an element whose array projects again is that element.
  struct PlainElement {
    Word array, index, count, width;
  };
  std::map<Word, PlainElement> plainElements;
  void shape(Word value, Word count, Word width) {
    auto &cell = cells.at(value);
    require(width &&
            (!cell.width || (cell.width == width && cell.count == count)));
    if (!cell.width) {
      arrays[cell.root].push_back(value);
      // An element's address formed earlier through a reference keeps its
      // value and becomes that element.
      for (auto it = identities.lower_bound({cell.root, cell.address, 0});
           it != identities.end() && std::get<0>(it->first) == cell.root &&
           std::get<1>(it->first) < cell.address + count * width;
           ++it)
        if (const auto at = std::get<1>(it->first) - cell.address;
            std::get<2>(it->first) == cell.type && at % width == 0 &&
            !(it->second & arrayTag) && !adopted.contains(it->second) &&
            elementIds.try_emplace(std::pair{value, at / width}, it->second)
                .second)
          adopted.emplace(it->second, Element{value, at / width});
    }
    cell.count = count;
    cell.width = width;
  }
  const Element *element(Word id) const {
    if (id & arrayTag)
      return &elements.at(id ^ arrayTag);
    auto it = adopted.find(id);
    return it == adopted.end() ? nullptr : &it->second;
  }
  Word base(Word id) const {
    const auto *e = element(id);
    return e ? e->cell : id;
  }
  // The storage a local designator names while its root is registered:
  // root, address and type. As in the evaluator, comparing and subtracting
  // pointers concern storage, not the generation of the object in it, so a
  // pointer formed before a move or construction designates the same
  // element as one formed after it; only an access checks the generation.
  std::optional<std::tuple<Word, Word, Word>> place(Word id) const {
    const auto *e = element(id);
    auto it = cells.find(e ? e->cell : id);
    if (it == cells.end() || (!roots.contains(it->second.root) &&
                              !retired.contains(it->second.root)))
      return std::nullopt;
    const auto &cell = it->second;
    return std::tuple{
        cell.root, cell.address - cell.origin + (e ? e->index * cell.width : 0),
        cell.type};
  }
  // Whether two local designators name the same object, as the evaluator's
  // pointer equality does: elements of one array at one index, or one part
  // selected by the same path from the same root, whatever generation each
  // was formed in. An array's end is its element, never a following field.
  std::optional<bool> sameObject(Word a, Word b) const {
    const auto *x = element(a), *y = element(b);
    const auto left = place(x ? x->cell : a), right = place(y ? y->cell : b);
    if (!left || !right)
      return std::nullopt;
    if (bool(x) != bool(y))
      return false;
    if (x && x->index != y->index)
      return false;
    const auto &l = cells.at(x ? x->cell : a), &r = cells.at(y ? y->cell : b);
    return *left == *right && l.width == r.width &&
           chargesAlike(l.length, r.length);
  }
  bool live(Word id) {
    id = base(id);
    if (id < stride) {
      auto it = cells.find(id);
      return it != cells.end() && held(it->second);
    }
    return region(id) != nullptr;
  }
  std::map<Word, Cell> cells;
  // Current-generation designators by (root, address, type), so forming
  // the same address again gives the same pointer value.
  std::map<std::tuple<Word, Word, Word>, Word> identities;
  // Each root's cells whose elements were designated (Storage::ArrayElement).
  std::map<Word, std::vector<Word>> arrays;
  Word stamp = 0;
  Word serial = 0;
  Root *rootFor(const Cell &cell) {
    auto it = roots.find(cell.root);
    if (it == roots.end())
      return nullptr;
    if (it->second.slot)
      follow(it->first, it->second);
    return &it->second;
  }
  // A region slot's root takes a new generation whenever its slot's epoch
  // moves: construction, destruction and relocation out of or into the
  // slot. A released region ends it for good. Earlier designators are then
  // stale for every access, while comparisons still concern the slot.
  void follow(Word id, Root &root) {
    auto *r = region(root.slot);
    const Word epoch = r ? r->epochs[offset(root.slot)] : ~Word(0);
    if (epoch == root.epoch)
      return;
    root.epoch = epoch;
    auto *slot = r && r->slots[offset(root.slot)]
                     ? &*r->slots[offset(root.slot)]
                     : nullptr;
    root.live = slot != nullptr;
    if (slot) {
      root.base = slot->address();
      root.size = slotBytes(*slot);
    }
    renew(id);
  }
  Word slotRoot(Word slot, Word limit) {
    auto [it, added] =
        slotRoots.try_emplace(slot, slotRootIds + slotRootSerial + 1);
    if (added) {
      require(slotRootSerial < limit &&
              slotRootIds + slotRootSerial + 1 < stride);
      // A vacant slot's root has no object: it is not live, and names the
      // slot itself, until a construction fills the slot (follow()).
      auto &object = region(slot)->slots[offset(slot)];
      Root root{0,
                0,
                object ? object->address() : slot,
                object ? slotBytes(*object) : 0,
                bool(object),
                ++stamp};
      root.slot = slot;
      root.epoch = region(slot)->epochs[offset(slot)];
      roots.emplace(slotRootIds + ++slotRootSerial, std::move(root));
    } else
      follow(it->second, roots.at(it->second));
    return it->second;
  }
  // A designator is current while its root keeps the generation it
  // observed; take, destruction, construction and relocation renew it.
  bool current(const Cell &cell) {
    auto *root = rootFor(cell);
    return root && root->generation == cell.generation;
  }
  bool held(const Cell &cell) { return current(cell) && rootFor(cell)->live; }
  // Whether two paths charge alike and select the same part: the same
  // selected count, and the same width and selector at each node up the
  // chain. Capture and borrow nodes have neither and record only how the
  // designator was formed, so an address formed through a reference has
  // the path of the one formed directly.
  bool chargesAlike(Word left, Word right) const {
    if (offset(left) != offset(right))
      return false;
    auto next = [&](Word node) {
      while (node && !paths.at(node).second)
        node = paths.at(node).first;
      return node;
    };
    for (auto a = next(left / stride), b = next(right / stride);;
         a = next(paths.at(a).first), b = next(paths.at(b).first)) {
      if (!a || !b)
        return a == b;
      if (a != b && paths.at(a).second != paths.at(b).second)
        return false;
    }
  }
  // Forgets every designator a root's current object handed out, so the
  // next address formed in it is a new cell charged by its own path. Each
  // table keyed by root and current object is cleared here and only here.
  // Cells already handed out keep their generation and fail as stale.
  void forget(Word id) {
    identities.erase(identities.lower_bound({id, 0, 0}),
                     identities.lower_bound({id + 1, 0, 0}));
    arrays.erase(id);
  }
  void renew(Word id) {
    roots.at(id).generation = ++stamp;
    roots.at(id).moved.clear();
    forget(id);
  }
  // Identifies a root by registration: a frame's binding, a static's
  // symbol, or, without a token, the address of an unregistered object.
  std::tuple<Word, Word, Word> rootKey(Word depth, Word token, Word base) {
    return {token & rootSymbol ? Word(0) : depth,
            (token & 0xffffffffu) | (token & rootSymbol), token ? 0 : base};
  }
  Word rootId(Word depth, Word token, Word base, Word size, Word limit) {
    auto [it, added] =
        rootIds.try_emplace(rootKey(depth, token, base), rootSerial + 1);
    if (added) {
      require(rootSerial < limit && rootSerial + 1 < slotRootIds);
      roots.emplace(++rootSerial, Root{std::get<0>(it->first), token, base,
                                       size, true, ++stamp});
    }
    auto &root = roots.at(it->second);
    require(!token || (root.base == base && root.size == size));
    return it->second;
  }
  // The root of the heap object holding an address: a unique owner's
  // object or an occupied region slot, registered on first use as forming
  // an address into it would register it. 0: no live heap object.
  Word heapRoot(Word address, Word limit) {
    if (const auto holder = ownerHolding(address))
      return rootId(0, 0, holder->first, holder->second, limit);
    if (const auto slot = slotHolding(address))
      return slotRoot(*slot, limit);
    // A live local's root (a member moved out through a pointer to it):
    // the innermost registered one holding the address.
    Word found = 0, extent = 0;
    for (const auto &[id, root] : roots)
      if (root.live && root.token && !root.slot && root.base <= address &&
          address - root.base < root.size && (!found || root.size < extent))
        found = id, extent = root.size;
    return found;
  }
  // heapRoot without registering one: a part moved out of a heap object
  // registered its root, so a read only consults existing roots.
  Root *heldRoot(Word address) {
    if (const auto holder = ownerHolding(address)) {
      const auto it = rootIds.find(rootKey(0, 0, holder->first));
      return it == rootIds.end() ? nullptr : &roots.at(it->second);
    }
    if (const auto slot = slotHolding(address)) {
      const auto it = slotRoots.find(*slot);
      return it == slotRoots.end() ? nullptr : &roots.at(it->second);
    }
    Root *found = nullptr;
    for (auto &[id, root] : roots)
      if (root.live && root.token && !root.slot && root.base <= address &&
          address - root.base < root.size &&
          (!found || root.size < found->size))
        found = &root;
    return found;
  }
  // The registered root a local service names, if it has been registered.
  Root *named(Word depth, Word token) {
    if (!token)
      return nullptr;
    auto it = rootIds.find(rootKey(depth, token, 0));
    return it == rootIds.end() ? nullptr : &roots.at(it->second);
  }
  // A designator formed through a reference records its root and the
  // generation it observed on its own path node (Storage::Capture).
  struct Captured {
    Word root, generation;
  };
  std::map<Word, Captured> captures;
  std::map<std::tuple<Word, Word, Word>, Word> captureNodes;
  // Objects with a cleanup that were moved out through a receiver, a pointer
  // or an element, by address and byte size (Storage::RetireWhole).
  // Invariant: a record never decides whether an object is destroyed. The
  // cleanup it answers also reads the object's own state, which the move
  // cleared, and a live object is destroyed and ends every record that
  // shares its storage. A record decides only what the evaluator charges for
  // a retired object. It ends with that cleanup, with its slot's or owner's
  // object, and at the latest with the request, where one left over is a
  // compiler defect.
  std::set<std::pair<Word, Word>> wholes;
  // Drops every record that shares storage with an object.
  void forgetWholes(Word address, Word size) {
    std::erase_if(wholes, [&](const auto &whole) {
      return whole.first < address + std::max<Word>(size, 1) &&
             address < whole.first + std::max<Word>(whole.second, 1);
    });
  }
  // The object Storage::ResolveCleanup reached after its lifetime ended or
  // through a stale pointer, by address and byte size: the first read its
  // cleanup makes fails as the evaluator's does (its tag, an owner's value,
  // a destructor's receiver). The first token-less check consumes it, and
  // the paired assignment's write clears it.
  struct Ended {
    Word address = 0, size = 0;
    bool contains(Word value) const {
      return size && value >= address && value - address < size;
    }
  } ended;
  bool endedAt(Word value) { return std::exchange(ended, {}).contains(value); }

  ConstantEvaluationFailure characters(Word pointer, Word count,
                                       std::string &output) {
    using F = ConstantEvaluationFailure;
    if (!count)
      return F::None;
    if (auto *e = element(pointer)) {
      auto it = cells.find(e->cell);
      if (it == cells.end() || it->second.type != SemanticType::Char ||
          it->second.width != 1)
        return F::NonConstantReference;
      auto &cell = it->second;
      if (e->index >= cell.count || count > cell.count - e->index)
        return F::InvalidOperands;
      if (!held(cell))
        return F::NonConstantReference;
      output.append(reinterpret_cast<const char *>(cell.address) + e->index,
                    count);
      return F::None;
    }
    if (auto it = cells.find(pointer); it != cells.end()) {
      if (it->second.type != SemanticType::Char || !held(it->second))
        return F::NonConstantReference;
      if (count != 1)
        return F::InvalidOperands;
      output.push_back(*reinterpret_cast<const char *>(it->second.address));
      return F::None;
    }
    auto *r = region(pointer);
    if (!r || r->element != SemanticType::Char)
      return F::NonConstantReference;
    auto start = offset(pointer);
    for (Word i = 0; i < count; ++i) {
      if (start + i >= r->slots.size())
        return F::InvalidOperands;
      auto &slot = r->slots[start + i];
      if (!slot)
        return F::NonConstantReference;
      output.push_back(static_cast<char>(slot->scalar));
    }
    return F::None;
  }
  uint32_t invoke(Word *p) {
    const auto depth = p[Depth], value = p[Second], type = p[Third];
    // The registered root a local service names (RootToken), if any.
    // An address formed through a reference binding (rootBorrowed) is
    // registered only by the capture on its path, never by the reference.
    const bool receiverRoot = p[RootToken] == rootReceiver;
    const bool borrowedRoot = !receiverRoot && p[RootToken] & rootBorrowed;
    const Word token = receiverRoot ? 0 : p[RootToken] & ~rootBorrowed;
    p[Answer] = 0;
    using S = macro_abi::Storage;
    using F = ConstantEvaluationFailure;
    const auto operation = static_cast<S>(p[First]);
    const Word aux = p[TextSize];
    auto fail = [&](F failure, Word detail = 0) {
      p[Failure] = static_cast<Word>(failure);
      p[Detail] = detail;
      return Failed;
    };
    auto charge = [&](Word amount) {
      if (amount > p[StepLimit] - p[Steps])
        return false;
      p[Steps] += amount;
      return true;
    };
    // A constant's first use in the request, as the evaluator's
    // storageLocation allocates it: a step, the allocation, a step for each
    // node of its value, then its heap units.
    auto useConstant = [&](Word heapUnits, Word nodes) -> std::uint32_t {
      if (!charge(1) || (allocations < limits.allocations && !charge(nodes))) {
        p[Steps] = p[StepLimit];
        return fail(F::ResourceLimit, ValueBudget);
      }
      if (allocations >= limits.allocations ||
          heapUnits > limits.heapUnits - units)
        return fail(F::ResourceLimit, HeapBudget);
      ++allocations;
      units += heapUnits;
      return Success;
    };
    auto rememberBorrow = [&](Word id, Word epoch, Word length) {
      require(length / stride < paths.size() && paths.size() < stride / 2 &&
              paths.size() <= p[StepLimit]);
      const auto index = paths.size();
      paths.push_back({length / stride, 0});
      borrowedPaths.emplace(index, Borrowed{id, epoch});
      return index * stride + offset(length);
    };
    auto rebuild = [&](Word path) {
      for (auto node = path / stride; node;) {
        auto [parent, word] = paths.at(node);
        if (!charge(word & UINT32_MAX))
          return fail(F::ResourceLimit, RebuildBudget);
        node = parent;
      }
      return Success;
    };
    // The evaluator's AddressOf for an element's address (an index below an
    // array, or a pointer to an element formed again, &*p): it projects the
    // array from the root, one step per selection above the element, which
    // the array cell's path (the element's own) counts. It projects only from
    // current storage, and stops at a payload node whose enum now holds
    // another variant, after charging the path down to it; the address is
    // then a plain subobject address, not an element pointer. Through a stale
    // or vacant root it charges nothing. Only a held root's tag is read: its
    // bytes are live. Answers nullopt for an element, else whether the plain
    // address's charge fit (a projection that runs out leaves the address's
    // own step to fail: Steps is then the limit).
    auto projectArray = [&](Word array) -> std::optional<bool> {
      const auto &cell = cells.at(array);
      std::optional<Word> plain;
      if (!held(cell))
        plain = 0;
      else if (const auto selected = guards.find(array);
               selected != guards.end())
        for (const auto &guard : selected->second) {
          std::uint32_t tag;
          std::memcpy(&tag, reinterpret_cast<const void *>(guard.tag),
                      sizeof tag);
          if (tag != guard.variant) {
            plain = guard.length;
            break;
          }
        }
      const Word above = offset(cell.length);
      const Word steps = plain ? *plain : above > 1 ? above - 1 : 0;
      if (!charge(steps)) {
        p[Steps] = p[StepLimit];
        return false;
      }
      return plain ? std::optional<bool>{true} : std::nullopt;
    };
    // A plain address at an element of an array cell's object: its own
    // cell, with the array's guards, which remembers the element.
    auto plainElement = [&](Word array, Word index, Word count, Word width) {
      require(serial < p[StepLimit] && serial + 1 < stride);
      auto cell = cells.at(array);
      cell.address += index * width;
      cell.interior = true;
      cell.count = cell.width = 0;
      cells.emplace(++serial, cell);
      if (const auto selected = guards.find(array); selected != guards.end())
        guards.emplace(serial, selected->second);
      plainElements.emplace(serial, PlainElement{array, index, count, width});
      return serial;
    };
    switch (operation) {
    case S::Erase: {
      require(value / stride < paths.size() && type && aux &&
              erased.size() < p[StepLimit]);
      take(sizeof(Erased));
      p[Answer] = erasedTag | (erased.size() * stride) | offset(value);
      erased.push_back({value, type, aux});
      return Success;
    }
    case S::Restore:
    case S::ErasedNodes: {
      require(value & erasedTag);
      auto &item = erased.at((value ^ erasedTag) / stride);
      require(offset(item.path) == offset(value));
      if (operation == S::Restore && item.tag != type)
        return fail(F::InvalidOperands);
      p[Answer] = operation == S::Restore ? item.path : item.nodes;
      return Success;
    }
    case S::Project: {
      // type: the node's width, and above it the part it selects.
      require((type & UINT32_MAX) && value / stride < paths.size() &&
              offset(value) < UINT32_MAX);
      auto key = std::pair{value / stride, type};
      auto [it, added] = indexes.try_emplace(key, paths.size());
      if (added) {
        require(paths.size() < stride / 2 && paths.size() <= p[StepLimit]);
        paths.push_back(key);
      }
      p[Answer] = it->second * stride + offset(value) + 1;
      // aux: a payload node's enum, as two words (address, byte size).
      if (aux) {
        require((type >> 32) > 0x10000);
        Word words[2];
        std::memcpy(words, reinterpret_cast<const void *>(aux), sizeof words);
        const auto [address, size] = std::pair{words[0], words[1]};
        require(address && size && address + size > address &&
                payloadEntries < p[StepLimit]);
        auto &node = payloadNodes[it->second];
        require(!node.length || node.length == offset(p[Answer]));
        node.length = offset(p[Answer]);
        auto &enums = node.enums;
        auto first = enums.upper_bound(address);
        if (first != enums.begin() &&
            std::prev(first)->first + std::prev(first)->second > address)
          --first;
        auto last = enums.lower_bound(address + size);
        payloadEntries -= std::distance(first, last);
        enums.erase(first, last);
        enums.emplace(address, size);
        ++payloadEntries;
      }
      return Success;
    }
    case S::Rebuild:
      return rebuild(value);
    case S::AllocateOwner: {
      if (!charge(1))
        return fail(F::ResourceLimit, ValueBudget);
      if (allocations >= limits.allocations || units >= limits.heapUnits)
        return fail(F::ResourceLimit, HeapBudget);
      require(type && type < objectLimit);
      auto size = (type + sizeof(Word) - 1) / sizeof(Word);
      take(size * sizeof(Word));
      Owned entry{OwnerStorage(size), 1, 0};
      Word ptr = entry.data.address();
      require(owners.emplace(ptr, std::move(entry)).second);
      ++allocations;
      ++units;
      p[Answer] = ptr;
      return Success;
    }
    case S::CommitOwner: {
      auto &entry = owners.at(value);
      require(type && aux && aux <= type && !entry.nodes);
      if (type > limits.heapUnits - (units - entry.units))
        return fail(F::ResourceLimit, HeapBudget);
      units = units - entry.units + type;
      entry.units = type;
      entry.nodes = aux;
      return Success;
    }
    case S::CheckOwner:
      if (!owners.contains(value) || !owners.at(value).units ||
          !owners.at(value).nodes)
        return fail(F::NonConstantReference);
      // The owned object was destroyed or taken through its address.
      if (auto it = rootIds.find(rootKey(0, 0, value));
          it != rootIds.end() && !roots.at(it->second).live)
        return fail(F::NonConstantReference);
      return Success;
    case S::FindOwner:
    case S::UpdateOwner: {
      auto it = owners.upper_bound(value);
      if (it == owners.begin())
        return Success;
      --it;
      auto &entry = it->second;
      if (value - it->first >= entry.data.size())
        return Success;
      require(entry.units);
      // An object still under construction is measured whole when its
      // owner commits it, so a write into it updates nothing yet.
      if (!entry.nodes)
        return Success;
      if (operation == S::FindOwner) {
        p[Answer] = it->first;
        return Success;
      }
      // Deltas are unsigned differences. Adding back the old subtree
      // restores the new total, even when the replacement is smaller.
      Word nodes = entry.nodes + aux, next = entry.units + type;
      require(nodes && nodes <= next);
      if (!charge(nodes)) {
        p[Steps] = p[StepLimit];
        return fail(F::ResourceLimit, ValueBudget);
      }
      if (next > limits.heapUnits - (units - entry.units))
        return fail(F::ResourceLimit, HeapBudget);
      units = units - entry.units + next;
      entry.nodes = nodes;
      entry.units = next;
      return Success;
    }
    case S::DestroyOwner: {
      auto &entry = owners.at(value);
      require(entry.units);
      // The owned object was destroyed or taken through its address and
      // not reconstructed: the owner's cleanup finds no object.
      if (auto it = rootIds.find(rootKey(0, 0, value));
          it != rootIds.end() && !roots.at(it->second).live)
        return fail(F::NonConstantReference);
      units -= entry.units;
      forgetWholes(value, entry.data.size());
      // The storage keeps its addresses until this request ends, so a later
      // allocation can never share an identity with a retired owner. What a
      // small one keeps is bounded by the allocation count.
      entry.units = 0;
      entry.data.retire();
      nativeBytes -= entry.data.size();
      if (auto it = rootIds.find(rootKey(0, 0, value)); it != rootIds.end()) {
        forget(it->second);
        roots.erase(it->second);
        // Its designators still name this allocation for comparison, as
        // the evaluator's heap pointers do; a new object gets a new root.
        retired.insert(it->second);
        rootIds.erase(it);
      }
      return Success;
    }
    case S::Allocate:
      if (!charge(1))
        return fail(F::ResourceLimit, ValueBudget);
      if (allocations >= limits.allocations)
        return fail(F::ResourceLimit, HeapBudget);
      if (!value || !std::has_single_bit(type))
        return fail(F::InvalidOperands);
      regions.emplace(++allocations, Region{value, type});
      p[Answer] = allocations * stride;
      return Success;
    case S::Release: {
      if (value < stride || offset(value))
        return fail(F::InvalidOperands);
      auto *r = region(value);
      if (!r)
        return fail(F::NonConstantReference);
      for (auto &slot : r->slots)
        if (slot) {
          if (r->element & liveCleanup)
            return fail(F::InvalidOperands);
          borrowed.erase(slot->address());
          slotAt.erase(slot->address());
          nativeBytes -= slot->record.size() * sizeof(Word);
        }
      units -= r->slots.size();
      regions.erase(value / stride);
      return Success;
    }
    case S::Type: {
      const auto element = offset(type);
      p[Answer] = value;
      if (!value)
        return Success;
      if (!live(value))
        return fail(F::NonConstantReference);
      if (element == SemanticType::Void)
        return Success;
      if (base(value) < stride)
        return cells.at(base(value)).type == element ? Success
                                                     : fail(F::UnsupportedType);
      auto &r = *region(value);
      if (r.element)
        return r.element == element ? Success : fail(F::UnsupportedType);
      // Null conversions and already-typed views never query target layout.
      if (auto observation = type / stride)
        p[NativeLayout] = observation;
      const auto size = aux % stride, alignment = aux / stride;
      require(size && std::has_single_bit(alignment));
      if (r.bytes % size || alignment > r.alignment)
        return fail(F::UnsupportedType);
      const auto count = r.bytes / size;
      if (count > limits.heapUnits - units)
        return fail(F::ResourceLimit, HeapBudget);
      if (!charge(count))
        return fail(F::ResourceLimit, RegionBudget);
      r.element = element;
      units += count;
      r.slots.resize(count);
      r.epochs.resize(count);
      return Success;
    }
    case S::ArrayElement: {
      const auto count = offset(aux), width = macro_abi::shapeWidth(aux);
      const bool signedIndex = aux >> 63;
      // Forming an element address keeps the index's bounds check; only
      // pointer arithmetic reaches the one-past endpoint.
      if ((signedIndex && type > INT64_MAX) || type >= count)
        return fail(F::InvalidOperands);
      if (const auto plain = projectArray(value)) {
        if (!*plain)
          return fail(F::ResourceLimit, AddressBudget);
        p[Answer] = plainElement(value, type, count, width);
        return Success;
      }
      shape(value, count, width);
      p[Answer] = designate(value, type, p[StepLimit]);
      return Success;
    }
    case S::ArrayShape:
      shape(value, offset(aux), macro_abi::shapeWidth(aux));
      return Success;
    case S::Derive: {
      const Word kind = type & 0xffffffff;
      require(value && kind && aux / stride < paths.size());
      // The referent's designator, recorded where the pointer resolved.
      const Borrowed *referent = nullptr;
      for (auto node = aux / stride; node && !referent;
           node = paths.at(node).first)
        if (auto it = borrowedPaths.find(node); it != borrowedPaths.end())
          referent = &it->second;
      require(referent);
      Word root, frame = 0, generation, origin = 0;
      bool immutable = false;
      if (referent->path < stride) {
        const auto &cell = cells.at(referent->path);
        root = cell.root;
        frame = cell.depth;
        immutable = cell.immutable;
        generation = referent->epoch;
        origin = cell.origin;
      } else {
        // A region slot's object is its own root.
        auto *r = region(referent->path);
        require(r && offset(referent->path) < r->slots.size());
        root = slotRoot(referent->path, p[StepLimit]);
        generation = roots.at(root).generation;
        origin = roots.at(root).base;
      }
      // The variants the part's path selects, above the referent and below
      // it, checked wherever the address is used (guardsFor, as Local's).
      auto selected = guardsFor(aux, value);
      if (!selected)
        return fail(F::UnsupportedExpression, UnrootedAddress);
      // A designator of a current object is the same pointer value however
      // it was formed, as Storage::Local's; one formed through a stale
      // pointer is itself stale.
      const auto found = roots.find(root);
      const bool stale =
          found == roots.end() || found->second.generation != generation;
      auto [it, added] = stale ? std::pair{identities.end(), true}
                               : identities.try_emplace(
                                     std::tuple{root, value, kind}, serial + 1);
      if (!stale && !added)
        if (auto cell = cells.find(it->second);
            cell == cells.end() || !chargesAlike(cell->second.length, aux) ||
            [&] {
              const auto held = guards.find(it->second);
              return held == guards.end() ? !selected->empty()
                                          : held->second != *selected;
            }()) {
          it->second = serial + 1;
          added = true;
        }
      if (!added) {
        p[Answer] = it->second;
        return Success;
      }
      require(serial < p[StepLimit] && serial + 1 < stride);
      cells.emplace(++serial, Cell{frame, root, value, kind, aux, immutable, 0,
                                   0, generation, true, origin});
      if (!selected->empty())
        guards.emplace(serial, std::move(*selected));
      p[Answer] = serial;
      return Success;
    }
    case S::Difference: {
      if (!value || !type)
        return fail(F::InvalidOperands);
      const auto *left = element(value), *right = element(type);
      if (left || right) {
        // Elements of one array: the same storage, whatever generation
        // each pointer was formed in.
        const auto array = [&](const Element *e) {
          return e ? place(e->cell) : std::nullopt;
        };
        const auto a = array(left), b = array(right);
        if (!a || a != b ||
            cells.at(left->cell).width != cells.at(right->cell).width ||
            !chargesAlike(cells.at(left->cell).length,
                          cells.at(right->cell).length))
          return fail(F::InvalidOperands);
        p[Answer] = left->index - right->index;
      } else if (value / stride != type / stride)
        return fail(F::InvalidOperands);
      else if (value >= stride)
        p[Answer] = offset(value) - offset(type);
      else if (const auto left = cells.find(value), right = cells.find(type);
               left != cells.end() && right != cells.end() &&
               (left->second.immutable || right->second.immutable) &&
               left->second.root != right->second.root)
        // A constant is its own allocation in the evaluator: subtracting
        // pointers into two of them, or into a constant and a frame, fails.
        return fail(F::InvalidOperands);
      // Scalar frame locations both have logical offset zero.
      return Success;
    }
    case S::Advance: {
      // aux >> 32: the members selected below an indexed referent, already
      // charged (or, with advanceCharges, not yet); the evaluator fails at
      // the index, before selecting them.
      const Word members = aux >> 32;
      const bool charges = aux & macro_abi::advanceCharges;
      const bool forming = aux & macro_abi::advanceForming;
      const Word mode =
          aux & UINT32_MAX &
          ~(macro_abi::advanceCharges | macro_abi::advanceForming |
            macro_abi::advanceNegative);
      require(mode < 4 || mode == 4 || mode == 6);
      require(!forming || (mode >= 4 && !charges && !members));
      require(!members || mode >= 4);
      const auto failed = [&](F failure) {
        if (!charges)
          p[Steps] -= std::min(members, p[Steps]);
        return fail(failure);
      };
      if (!value || (!(mode & 2) && type > INT64_MAX) ||
          type == (Word(1) << 63))
        return failed(mode & 4 ? F::NonConstantReference : F::InvalidOperands);
      auto delta = std::bit_cast<int64_t>(type);
      if (mode & 1)
        delta = -delta;
      if (!live(value)) {
        // A released allocation, or an object its owner destroyed, fails
        // at the index; a dead local's object only after the whole locate.
        const auto cell = cells.find(base(value));
        if (base(value) >= stride ||
            (cell != cells.end() && !rootFor(cell->second)))
          return failed(F::NonConstantReference);
        // An index past a dead local's array still fails at the index:
        // for an access (p[i]) one past the end as well, as its resolve
        // would on a live array.
        if (const auto *e = element(value);
            e && cell != cells.end() &&
            (e->index > INT64_MAX || delta < -int64_t(e->index) ||
             delta >= int64_t(cell->second.count) - int64_t(e->index) +
                          ((mode & 4) ? 0 : 1)))
          return failed(F::InvalidOperands);
        // A plain address in a live frame moves nowhere: the evaluator
        // fails at the index before it checks the object's generation.
        if (delta && cell != cells.end() && !element(value))
          return failed(F::InvalidOperands);
        // Arithmetic (no access) on a pointer into an ended local of a live
        // frame: the evaluator checks only the frame and the bounds, never
        // the object's lifetime, so the pointer moves as a live one does.
        if (mode < 4 && cell != cells.end()) {
          if (const auto *e = element(value))
            p[Answer] = designate(e->cell, e->index + delta, p[StepLimit]);
          else
            p[Answer] = value;
          return Success;
        }
        // Forming an address checks no lifetime: the element is answered
        // below.
        if (!forming) {
          // A negative index below the referent: the evaluator fails there,
          // after the same locate, before it checks the object's lifetime.
          if (aux & macro_abi::advanceNegative && cell != cells.end()) {
            if (charges && !charge(members)) {
              p[Steps] = p[StepLimit];
              return fail(F::ResourceLimit, ValueBudget);
            }
            return fail(F::InvalidOperands);
          }
          // The whole locate is charged first.
          if (charges && !charge(members)) {
            p[Steps] = p[StepLimit];
            return fail(F::ResourceLimit, ValueBudget);
          }
          return fail(F::NonConstantReference);
        }
      }
      if (auto *e = element(value)) {
        const auto count = cells.at(e->cell).count;
        if (e->index > INT64_MAX || delta < -int64_t(e->index) ||
            delta > int64_t(count) - int64_t(e->index))
          return failed(F::InvalidOperands);
        p[Answer] = designate(e->cell, e->index + delta, p[StepLimit]);
        return Success;
      }
      auto *r = region(value);
      auto index = r ? offset(value) : 0;
      auto count = r ? r->slots.size() : 0;
      if (index > count || delta < -int64_t(index) ||
          delta > int64_t(count - index))
        return failed(F::InvalidOperands);
      p[Answer] = value + delta;
      return Success;
    }
    case S::Relocate: {
      if (aux > INT64_MAX)
        return fail(F::InvalidOperands);
      if (!charge(aux))
        return fail(F::ResourceLimit, RangeBudget);
      if (!aux)
        return Success;
      if (base(value) < stride || base(type) < stride) {
        // Resolution only needs the local's frame to still be active.
        auto check = [&](Word id) {
          if (base(id) < stride) {
            auto found = cells.find(base(id));
            if (found == cells.end())
              return F::NonConstantReference;
            auto *e = element(id);
            return e && e->index >= found->second.count ? F::InvalidOperands
                                                        : F::None;
          }
          auto *r = region(id);
          if (!r || !r->element)
            return F::NonConstantReference;
          return offset(id) < r->slots.size() ? F::None : F::InvalidOperands;
        };
        for (auto id : {value, type})
          if (auto error = check(id); error != F::None)
            return fail(error);
        // The evaluator refuses an element or field as either end once both
        // resolve, before it looks at either object.
        auto subobject = [&](Word id) {
          return base(id) < stride &&
                 (element(id) || cells.at(base(id)).interior);
        };
        if (subobject(value) || subobject(type))
          return fail(F::UnsupportedType, IndexedLifetime);
        // Past its first element a whole local has nothing to relocate.
        if (aux != 1)
          return fail(F::InvalidOperands);
        // Each end is a whole scalar local or a heap slot. Like the
        // evaluator, relocation asks only whether the object is live now,
        // not whether the pointer to it was formed in its current lifetime.
        Cell *source = base(type) < stride ? &cells.at(base(type)) : nullptr;
        Cell *target = base(value) < stride ? &cells.at(base(value)) : nullptr;
        // A record relocates between two whole registered locals of one
        // size. Its bytes carry any owned storage and active state: the
        // host's owners and regions are keyed by their data, not by the
        // record holding them, and the source's lifetime ends.
        const bool record = (source && (source->type & recordTag)) ||
                            (target && (target->type & recordTag));
        if (record && source && target && source->type != target->type)
          return fail(F::NonConstantReference);
        if (target && target->immutable)
          return fail(F::NonConstantReference);
        auto *from = source ? nullptr : region(type);
        auto *to = target ? nullptr : region(value);
        const Word kind = source ? source->type : from->element;
        require(kind == (target ? target->type : to->element));
        auto *sourceRoot = source ? rootFor(*source) : nullptr;
        auto *targetRoot = target ? rootFor(*target) : nullptr;
        require((!source || sourceRoot) && (!target || targetRoot));
        const bool held =
            source ? sourceRoot->live : bool(from->slots[offset(type)]);
        const bool occupied =
            target ? targetRoot->live : bool(to->slots[offset(value)]);
        // A whole local's record bytes, the size a heap slot's record of
        // the same element kind holds.
        const auto whole = [](const Cell *cell, const Root *root) {
          return !cell || (!cell->interior && root->base == cell->address &&
                           root->size && root->size < objectLimit);
        };
        if (record)
          require(whole(source, sourceRoot) && whole(target, targetRoot) &&
                  (!source || !target || sourceRoot->size == targetRoot->size));
        if (!held || occupied)
          return fail(F::InvalidOperands, OccupiedSlot);
        if (record && !source) {
          // From a heap slot into a whole local.
          auto &slot = from->slots[offset(type)];
          require(slot->record.size() * sizeof(Word) >= targetRoot->size);
          std::memcpy(reinterpret_cast<void *>(target->address),
                      reinterpret_cast<const void *>(slot->address()),
                      targetRoot->size);
          nativeBytes -= slot->record.size() * sizeof(Word);
          vacated(*from, type);
          slot.reset();
          targetRoot->live = true;
          renew(target->root);
          return Success;
        }
        if (record && !target) {
          // From a whole local into a heap slot.
          const auto words = std::max<Word>(
              1, (sourceRoot->size + sizeof(Word) - 1) / sizeof(Word));
          take(words * sizeof(Word));
          auto &slot = to->slots[offset(value)];
          slot.emplace();
          slot->record = Words(words);
          std::memcpy(reinterpret_cast<void *>(slot->address()),
                      reinterpret_cast<const void *>(source->address),
                      sourceRoot->size);
          filled(*to, value);
          sourceRoot->live = false;
          renew(source->root);
          return Success;
        }
        if (record) {
          std::memcpy(reinterpret_cast<void *>(target->address),
                      reinterpret_cast<const void *>(source->address),
                      sourceRoot->size);
          sourceRoot->live = false;
          renew(source->root);
          targetRoot->live = true;
          renew(target->root);
          return Success;
        }
        auto domain = constantIntegerDomain(
            SemanticType(static_cast<SemanticType::Kind>(kind)));
        const size_t width = domain ? domain->width / 8 : 1;
        require(width && width <= sizeof(Word));
        Word scalar = 0;
        // Both objects begin new lifetimes: every earlier designator of
        // either is stale for later reads, writes and construction.
        if (source) {
          std::memcpy(&scalar, reinterpret_cast<const void *>(source->address),
                      width);
          sourceRoot->live = false;
          renew(source->root);
        } else {
          scalar = from->slots[offset(type)]->scalar;
          vacated(*from, type);
          from->slots[offset(type)].reset();
        }
        if (target) {
          std::memcpy(reinterpret_cast<void *>(target->address), &scalar,
                      width);
          targetRoot->live = true;
          renew(target->root);
        } else {
          to->slots[offset(value)].emplace().scalar = scalar;
          filled(*to, value);
        }
        return Success;
      }
      auto *to = region(value), *from = region(type);
      if (!to || !to->element)
        return fail(F::NonConstantReference);
      if (offset(value) >= to->slots.size())
        return fail(F::InvalidOperands);
      if (!from || !from->element)
        return fail(F::NonConstantReference);
      require(to->element == from->element);
      for (Word i = 0; i < aux; ++i) {
        if (offset(value) + i >= to->slots.size() ||
            offset(type) + i >= from->slots.size())
          return fail(F::InvalidOperands);
        auto &src = from->slots[offset(type) + i],
             &dst = to->slots[offset(value) + i];
        if (!src || dst)
          return fail(F::InvalidOperands, OccupiedSlot);
        vacated(*from, type + i);
        dst = std::move(src);
        src.reset();
        filled(*to, value + i);
      }
      return Success;
    }
    case S::ConstructText:
    case S::DestroyChars: {
      // Main's constant text storage, as the evaluator runs it: the count is
      // charged before any slot is touched, then each character slot is
      // checked and changed in turn (construction forward into vacant slots,
      // destruction backward from the last live one). The emitter checked
      // the source interval before this call.
      const bool construct = operation == S::ConstructText;
      const Word count = construct ? aux : type;
      if (!construct && count > INT64_MAX)
        return fail(F::InvalidOperands);
      if (!charge(count))
        return fail(F::ResourceLimit, RangeBudget);
      if (!count)
        return Success;
      // Only constant allocations hold character slots of their own; a
      // local's characters live and end with their root.
      if (base(value) < stride)
        return cells.contains(base(value))
                   ? fail(F::UnsupportedType, IndexedLifetime)
                   : fail(F::NonConstantReference);
      auto *r = region(value);
      if (!r || r->element != Word(SemanticType::Char))
        return fail(F::NonConstantReference);
      for (Word i = 0; i < count; ++i) {
        const Word at = construct ? i : count - 1 - i;
        if (offset(value) + at >= r->slots.size())
          return fail(F::InvalidOperands);
        auto &slot = r->slots[offset(value) + at];
        if (construct) {
          if (slot)
            return fail(F::InvalidOperands, OccupiedSlot);
          slot.emplace().scalar =
              reinterpret_cast<const unsigned char *>(type)[i];
          filled(*r, value + at);
        } else {
          if (!slot)
            return fail(F::InvalidOperands, VacantSlot);
          vacated(*r, value + at);
          nativeBytes -= slot->record.size() * sizeof(Word);
          slot.reset();
        }
      }
      return Success;
    }
    case S::ConstructObject:
    case S::ConstructDefault:
    case S::BorrowObject:
    case S::Construct:
    case S::Destroy:
    case S::Take:
    case S::Read: {
      const bool construct = operation == S::Construct ||
                             operation == S::ConstructObject ||
                             operation == S::ConstructDefault;
      // A constructor call runs before the evaluator's final write notices
      // a stale local pointer: answer 0 and let the caller ask again.
      const bool deferStale =
          operation == S::ConstructObject && (aux & macro_abi::deferStale);
      const Word size = operation == S::ConstructObject
                            ? (aux & ~macro_abi::deferStale)
                            : aux;
      if (base(value) < stride) {
        auto found = cells.find(base(value));
        if (found == cells.end() || found->second.type != type)
          return fail(F::NonConstantReference);
        auto &cell = found->second;
        const auto *selected = element(value);
        if (selected && selected->index >= cell.count)
          return fail(F::InvalidOperands);
        // An element's cleanup runs in place before the whole root retires
        // (G4); only taking an element out is outside the evaluator.
        if (selected && operation == S::Take)
          return fail(F::UnsupportedType, IndexedLifetime);
        if (cell.interior && operation == S::Take)
          return fail(F::UnsupportedType, IndexedLifetime);
        // Construction through an element or field cannot revive a
        // retired root: only the whole object begins a new lifetime.
        if ((selected || cell.interior) && construct &&
            !(rootFor(cell) && rootFor(cell)->live))
          return fail(F::NonConstantReference);
        if (!current(cell)) {
          // Default construction evaluates its default value before the
          // final write notices that an earlier local pointer is stale.
          if (operation == S::ConstructDefault && !charge(1))
            return fail(F::ResourceLimit, ValueBudget);
          if (deferStale) {
            p[Answer] = 0;
            return Success;
          }
          return fail(F::NonConstantReference);
        }
        auto &root = *rootFor(cell);
        if (construct) {
          if (root.live)
            return fail(F::InvalidOperands, OccupiedSlot);
          if (operation == S::ConstructDefault && !charge(1))
            return fail(F::ResourceLimit, ValueBudget);
          root.live = true;
          p[Answer] = cell.address;
          // A whole local record is stored by the caller into the answered
          // address, as a heap slot's record is.
          if (operation == S::ConstructObject) {
            require(cell.type & recordTag);
            renew(cell.root);
            return Success;
          }
          require(!(cell.type & recordTag));
          const auto domain = constantIntegerDomain(
              SemanticType(static_cast<SemanticType::Kind>(cell.type)));
          const size_t width = domain ? domain->width / 8 : 1;
          require(width && width <= sizeof(Word));
          if (operation == S::ConstructDefault)
            std::memset(reinterpret_cast<void *>(p[Answer]), 0, width);
          else
            std::memcpy(reinterpret_cast<void *>(p[Answer]), &aux, width);
          renew(cell.root);
          return Success;
        }
        if (!root.live)
          return fail(F::NonConstantReference,
                      (operation == S::Destroy || operation == S::BorrowObject)
                          ? Word(VacantSlot)
                          : Word(0));
        // A borrow reads the whole pointee (aux: its byte size), so a part
        // moved out of it fails, as the evaluator's readLocation does.
        if (operation == S::Read && aux &&
            movedOver(root,
                      cell.address +
                          (selected ? selected->index * cell.width : Word(0)),
                      aux))
          return fail(F::NonConstantReference);
        if (operation == S::Read) {
          if (!charge(offset(cell.length))) {
            p[Steps] = p[StepLimit];
            return fail(F::ResourceLimit, ValueBudget);
          }
          p[TextSize] =
              rememberBorrow(base(value), cell.generation, cell.length);
        } else if (cell.immutable)
          return fail(F::NonConstantReference);
        // A cleanup locates the object through the designator's path.
        if (operation == S::BorrowObject)
          p[TextSize] = cell.length;
        // Destroying any part retires the whole root, as in the evaluator.
        if (operation == S::Destroy) {
          root.live = false;
          renew(cell.root);
        } else
          p[Answer] =
              cell.address + (selected ? selected->index * cell.width : 0);
        return Success;
      }
      auto *r = region(value);
      if (!r || !r->element || r->element != type)
        return fail(F::NonConstantReference);
      if (offset(value) >= r->slots.size())
        return fail(F::InvalidOperands);
      auto &slot = r->slots[offset(value)];
      if (construct) {
        if (slot)
          return fail(F::InvalidOperands, OccupiedSlot);
        if (operation == S::ConstructDefault && !charge(1))
          return fail(F::ResourceLimit, ValueBudget);
        slot.emplace();
        if (operation == S::ConstructObject) {
          require((type & recordTag) && size < objectLimit);
          const auto words =
              std::max<Word>(1, (size + sizeof(Word) - 1) / sizeof(Word));
          take(words * sizeof(Word));
          slot->record = Words(words);
          p[Answer] = slot->address();
        } else
          slot->scalar = aux;
        filled(*r, value);
      } else {
        if (!slot)
          return fail(F::NonConstantReference,
                      (operation == S::Destroy || operation == S::BorrowObject)
                          ? Word(VacantSlot)
                          : Word(0));
        if (operation == S::Destroy) {
          vacated(*r, value);
          nativeBytes -= slot->record.size() * sizeof(Word);
          slot.reset();
        } else {
          p[Answer] = slot->address();
          if (operation == S::Read && aux)
            if (const auto it = slotRoots.find(value);
                it != slotRoots.end() &&
                movedOver(roots.at(it->second), p[Answer], aux))
              return fail(F::NonConstantReference);
          if (operation == S::Read) {
            borrowed[p[Answer]] = {value, r->epochs[offset(value)]};
            p[TextSize] = rememberBorrow(value, r->epochs[offset(value)], 0);
          }
        }
      }
      return Success;
    }
    case S::Static:
    case macro_abi::Storage::Local: {
      const Word frame = operation == S::Static ? Word(0) : depth;
      const Word size = (type >> 32) & 0x3fffffff, kind = type & 0xffffffff;
      // An element or field: selected by the address-of itself, or reached
      // through a designator whose path already selects one.
      const bool subobject =
          (type >> 63) || ((type >> 62 & 1) && offset(aux) != 0);
      // An address formed through a reference to a caller's local names
      // that caller's root and inherits the reference's generation: an
      // address formed through a stale reference is itself stale.
      require(aux / stride < paths.size());
      // The variants the address selects below payload nodes on its path.
      auto selected = guardsFor(aux, value);
      const Captured *origin = nullptr;
      if (operation == S::Local)
        for (auto node = aux / stride; node; node = paths.at(node).first)
          if (auto found = captures.find(node); found != captures.end()) {
            if (auto it = roots.find(found->second.root);
                it == roots.end() ||
                (value >= it->second.base &&
                 value - it->second.base < std::max<Word>(1, it->second.size)))
              origin = &found->second;
            break;
          }
      Root *originRoot = nullptr;
      bool interior = subobject;
      if (origin) {
        auto it = roots.find(origin->root);
        originRoot = it == roots.end() ? nullptr : &it->second;
        interior =
            interior || (originRoot && (value != originRoot->base ||
                                        (size && size != originRoot->size)));
        if (!originRoot || origin->generation != originRoot->generation) {
          require(serial < p[StepLimit] && serial + 1 < stride);
          if (!selected)
            return fail(F::UnsupportedExpression, UnrootedAddress);
          cells.emplace(++serial, Cell{originRoot ? originRoot->depth : frame,
                                       origin->root, value, kind, aux, false, 0,
                                       0, origin->generation, interior});
          if (!selected->empty())
            guards.emplace(serial, std::move(*selected));
          p[Answer] = serial;
          return Success;
        }
      }
      // The address of a slot object destroyed through the reference since
      // it was borrowed still names that slot, which a construction may
      // fill again, as in the evaluator.
      if (operation == S::Local && !subobject)
        for (auto node = aux / stride; node; node = paths.at(node).first)
          if (auto held = borrowedPaths.find(node);
              held != borrowedPaths.end()) {
            const auto id = held->second.path;
            auto *r = region(id);
            if (r && r->element == kind && offset(id) < r->slots.size() &&
                !r->slots[offset(id)] &&
                r->epochs[offset(id)] == held->second.epoch + 1) {
              p[Answer] = id;
              return Success;
            }
            break;
          }
      require(value && kind && p[Steps] && p[Steps] <= p[StepLimit]);
      if (auto existing = borrowed.find(value); existing != borrowed.end()) {
        const auto id = existing->second.path;
        auto *r = region(id);
        if (r && r->element == kind && offset(id) < r->slots.size() &&
            r->slots[offset(id)] && r->slots[offset(id)]->address() == value &&
            r->epochs[offset(id)] == existing->second.epoch) {
          p[Answer] = id;
          return Success;
        }
        borrowed.erase(existing);
      }
      // A unique owner's object outlives the frame that formed its address,
      // even through a reference parameter: its lifetime is the owner's
      // object root, which the owner's own uses check.
      const bool owned = ownerObject(value);
      const bool through = (borrowedRoot || receiverRoot) && !origin && !owned;
      const auto holder = through ? ownerHolding(value) : std::nullopt;
      const auto slot = through && !holder ? slotHolding(value) : std::nullopt;
      // Through a reference the root is the referent's: its capture, its
      // owner's object or its region slot. A referent the host cannot place
      // (a local the frame never lent) keeps the reference's own
      // registration, where addresses formed through it are adopted.
      // The emitter sends rootBorrowed with no token only for a place rooted
      // at a loan, and a loan's referent is always one of the above: a
      // caller's captured local, an owner's object or a region slot. A
      // referent the frame can name otherwise has its own binding token.
      // So this is a compiler defect, refused as one, never a macro's
      // failure (procedural_worker covers it).
      if (borrowedRoot && !origin && !owned && !holder && !slot && !token)
        return fail(F::UnsupportedExpression, UnrootedAddress);
      const Word root =
          origin   ? origin->root
          : owned  ? rootId(0, 0, value, size, p[StepLimit])
          : holder ? rootId(0, 0, holder->first, holder->second, p[StepLimit])
          : slot   ? slotRoot(*slot, p[StepLimit])
          : token  ? rootId(frame, token, p[RootBase],
                            (token >> 32) & 0x3fffffff, p[StepLimit])
          : receiverRoot ? rootId(frame, 0, value, size, p[StepLimit])
                         : 0;
      if (!root)
        return fail(F::UnsupportedExpression, UnrootedAddress);
      // An address formed through a reference to an element of an array
      // whose elements were already designated is that element, wherever
      // the address came from, so it compares and steps as one.
      if ((type >> 62 & 1) && size)
        if (auto found = arrays.find(root); found != arrays.end())
          for (const auto id : found->second)
            if (auto array = cells.find(id);
                array != cells.end() && array->second.type == kind &&
                array->second.width == size && value >= array->second.address &&
                value - array->second.address <
                    array->second.count * array->second.width &&
                (value - array->second.address) % size == 0) {
              // As in the evaluator, forming an element's address projects
              // the array from its root: one step per selection above the
              // element. A directly indexed local array has none. The
              // evaluator ignores a projection that runs out (the address
              // is then not an element's), so the step the address itself
              // charges is the one that fails, naming the step limit.
              if (const auto above = offset(array->second.length);
                  above > 1 && !charge(above - 1)) {
                p[Steps] = p[StepLimit];
                return fail(F::ResourceLimit, AddressBudget);
              }
              p[Answer] = designate(id, (value - array->second.address) / size,
                                    p[StepLimit]);
              return Success;
            }
      if (!selected)
        return fail(F::UnsupportedExpression, UnrootedAddress);
      auto [it, added] =
          identities.try_emplace(std::tuple{root, value, kind}, serial + 1);
      // The same bytes reached by a path that charges differently, or
      // through another payload variant, hold another object: as in the
      // evaluator, its designator is charged and checked by its own path.
      if (auto cell = cells.find(it->second);
          !added && cell != cells.end() &&
          (!chargesAlike(cell->second.length, aux) || [&] {
            const auto held = guards.find(it->second);
            return held == guards.end() ? !selected->empty()
                                        : held->second != *selected;
          }())) {
        it->second = serial + 1;
        added = true;
      }
      if (added) {
        require(serial < p[StepLimit] && serial + 1 < stride);
        cells.emplace(++serial, Cell{roots.at(root).depth, root, value, kind,
                                     aux, operation == S::Static, 0, 0,
                                     roots.at(root).generation, interior});
        if (!selected->empty())
          guards.emplace(serial, std::move(*selected));
        if (roots.at(root).slot)
          cells.at(serial).origin = roots.at(root).base;
      }
      p[Answer] = it->second;
      return Success;
    }
    case S::CheckPath: {
      Word selected = value;
      if (selected & erasedTag) {
        const auto index = (selected ^ erasedTag) / stride;
        require(index < erased.size());
        const auto &item = erased[index];
        require(offset(item.path) == offset(selected));
        selected = item.path;
      }
      require(selected / stride < paths.size());
      for (auto node = selected / stride; node; node = paths.at(node).first) {
        if (auto local = captures.find(node); local != captures.end()) {
          const auto found = roots.find(local->second.root);
          if (found == roots.end() ||
              found->second.generation != local->second.generation ||
              !found->second.live)
            return fail(F::NonConstantReference);
        }
        if (auto captured = borrowedPaths.find(node);
            captured != borrowedPaths.end()) {
          auto id = captured->second.path;
          if (id < stride) {
            auto it = cells.find(id);
            if (it == cells.end() || !held(it->second) ||
                it->second.generation != captured->second.epoch)
              return fail(F::NonConstantReference);
          } else {
            auto *r = region(id);
            if (!r || offset(id) >= r->slots.size() || !r->slots[offset(id)] ||
                r->epochs[offset(id)] != captured->second.epoch)
              return fail(F::NonConstantReference);
          }
        }
      }
      // type: the referent's address. Each payload enum on the path must
      // still hold the variant the path selects, as the evaluator finds
      // when it projects the path (the enum's bytes are live: the path's
      // roots were checked above). The guards come shallowest first.
      // Without the address (or through an erased handle) the variants of
      // a path through a payload node cannot be checked: refuse it rather
      // than read a variant the enum may no longer hold.
      if (!payloadNodes.empty() && (!type || (value & erasedTag))) {
        for (auto node = selected / stride; node; node = paths.at(node).first)
          if (payloadNodes.contains(node))
            return fail(F::UnsupportedExpression, UncheckedVariant);
      } else if (!payloadNodes.empty()) {
        auto selectedGuards = guardsFor(selected, type);
        if (!selectedGuards)
          return fail(F::UnsupportedExpression, UnrootedAddress);
        for (const auto &guard : *selectedGuards) {
          std::uint32_t tag;
          std::memcpy(&tag, reinterpret_cast<const void *>(guard.tag),
                      sizeof tag);
          if (tag == guard.variant)
            continue;
          // The read projects the path down to the first node whose enum
          // holds another variant, charging each node it reaches.
          if (!charge(guard.length)) {
            p[Steps] = p[StepLimit];
            return fail(F::ResourceLimit, ValueBudget);
          }
          return fail(F::InvalidOperands);
        }
      }
      return Success;
    }
    case S::Capture: {
      require(value && aux / stride < paths.size() &&
              paths.size() < stride / 2 && paths.size() <= p[StepLimit]);
      // Only a local is captured, and a local always has a token. Without
      // one the root would be found by address, which a later object of the
      // frame may share.
      require(token);
      const Word root =
          rootId(depth, token, value, (token >> 32) & 0x3fffffff, p[StepLimit]);
      if ((type & captureReference) && !roots.at(root).live)
        return fail(F::NonConstantReference);
      const auto observed = roots.at(root).generation;
      const auto [it, added] = captureNodes.try_emplace(
          std::tuple{aux / stride, root, observed}, paths.size());
      if (added) {
        paths.push_back({aux / stride, 0});
        captures.emplace(it->second, Captured{root, observed});
      }
      p[Answer] = it->second * stride + offset(aux);
      return Success;
    }
    case S::ResetValue:
      // Plain assignment restores a vacant local in its current generation,
      // so an address formed while it was vacant designates the new value.
      // The next designator formed from the local is a new cell, charged by
      // its own path.
      if (auto *root = named(depth, token))
        root->moved.clear();
      if (auto *root = named(depth, token); root && !root->live) {
        root->live = true;
        forget(rootIds.at(rootKey(depth, token, 0)));
      }
      return Success;
    case S::Vacate:
      // No token: a part moved out of a heap object (vacatedPart), which
      // the evaluator retires in the object's allocation as it does in a
      // local's, so an access through a pointer into it fails. A local the
      // host cannot register holds no heap object.
      if (!token) {
        if (const auto id = type & macro_abi::vacatedPart
                                ? heapRoot(value, p[StepLimit])
                                : 0) {
          const Word size = type & ~macro_abi::vacatedPart;
          roots.at(id).moved.push_back(
              {value, value + std::max<Word>(size, 1)});
        }
        return Success;
      }
      if (auto *root = named(depth, token)) {
        // A field stays a part of its record even where it spans all of it.
        const Word size = type & ~macro_abi::vacatedPart;
        if (!(type & macro_abi::vacatedPart) && value == root->base &&
            size >= root->size) {
          root->live = false;
          renew(rootIds.at(rootKey(depth, token, 0)));
        } else
          root->moved.push_back({value, value + std::max<Word>(size, 1)});
      }
      return Success;
    case S::CheckMoved: {
      const bool write = type & macro_abi::movedWrite;
      const bool array = type & macro_abi::enclosingArray;
      const bool path = type & macro_abi::movedChargesPath;
      const bool retire = type & macro_abi::movedRetire;
      const Word retired = retire ? (type >> macro_abi::movedRetireShift) &
                                        macro_abi::movedRetireCountMask
                                  : 0;
      require(write || !array);
      // A deferred path follows a member read's resolve (an overlap check)
      // or a borrowed part's (movedWrite | enclosingArray: covered only).
      require(!path || array || !write);
      // A retire is a member read's second check, with its count.
      require(!retire || (path && !write && !array && retired));
      const Word size =
          type &
          ~(macro_abi::movedWrite | macro_abi::enclosingArray |
            macro_abi::movedChargesPath | macro_abi::movedRetire |
            (macro_abi::movedRetireCountMask << macro_abi::movedRetireShift));
      // A retire (after the member read's checks): one charge, the
      // referent's own path (a cell's; none for a region slot's or a heap
      // object's) with the count. A budget short of it stops before any of
      // it. It checks nothing again: the move may have marked the member.
      if (retire) {
        Word own = 0;
        if (aux && base(aux) < stride)
          if (auto it = cells.find(base(aux)); it != cells.end())
            own = offset(it->second.length);
        if (!charge(own + retired))
          return fail(F::ResourceLimit, PathBudget);
        return Success;
      }
      const auto check = [&](Root &root) {
        if (array ? coveredBy(root, value, size)
                  : movedOver(root, value, size, write))
          return false;
        if (write && !array)
          restore(root, value, size);
        return true;
      };
      // No designator: a member of a heap object read by name, whose
      // object the host finds by address.
      // With movedWrite | enclosingArray: a loan passed on, which fails
      // only inside or as a moved part and restores nothing.
      if (!aux) {
        require(!path && (!write || array));
        if (auto *root = heldRoot(value); root && !check(*root))
          return fail(F::NonConstantReference);
        return Success;
      }
      // A region slot's pointer: the slot's object is its own root, found
      // by address, and its designator has no path to charge.
      if (base(aux) >= stride) {
        if (const auto id = heapRoot(value, p[StepLimit]);
            id && !check(roots.at(id)))
          return fail(F::NonConstantReference);
        return Success;
      }
      if (auto it = cells.find(base(aux)); it != cells.end()) {
        if (auto *root = rootFor(it->second); root && !check(*root))
          return fail(F::NonConstantReference);
        // The referent's path its resolve deferred (resolveDeferPath).
        if (path && !charge(offset(it->second.length))) {
          p[Steps] = p[StepLimit];
          return fail(F::ResourceLimit, ValueBudget);
        }
      }
      return Success;
    }
    case S::CheckWrite:
      // No token: a named write into a member of a heap object, which fails
      // inside a moved part and restores the moved parts it covers.
      if (!token) {
        if (const auto id = type & macro_abi::enclosingArray
                                ? 0
                                : heapRoot(value, p[StepLimit])) {
          auto &root = roots.at(id);
          if (movedOver(root, value, type, true))
            return fail(F::NonConstantReference);
          restore(root, value, type);
        }
        return Success;
      }
      if (auto *root = named(depth, token)) {
        // An index past its array: the array's range, which fails under a
        // moved part enclosing it or equal to it, and writes nothing.
        if (type & macro_abi::enclosingArray) {
          if (!root->live ||
              coveredBy(*root, value, type & ~macro_abi::enclosingArray))
            return fail(F::NonConstantReference);
          return Success;
        }
        if (!root->live || movedOver(*root, value, type, true))
          return fail(F::NonConstantReference);
        restore(*root, value, type);
      }
      return Success;
    case S::RetireWhole:
      wholes.insert({value, type});
      return Success;
    case S::CheckWhole:
      // A live object (aux): every record of its storage is of an object
      // that is gone.
      if (aux) {
        forgetWholes(value, type);
        return Success;
      }
      // The retired object itself, once, with the records of its members,
      // whose own cleanups are skipped with it; or a member of one, which
      // the evaluator skips as long as an enclosing part is retired.
      p[Answer] = wholes.contains({value, type});
      if (p[Answer]) {
        forgetWholes(value, type);
        return Success;
      }
      p[Answer] = std::ranges::any_of(wholes, [&](const auto &whole) {
        return whole.first <= value &&
               value + std::max<Word>(type, 1) <= whole.first + whole.second &&
               type < whole.second;
      });
      return Success;
    case S::Unpublished:
      return fail(F::UnsupportedExpression, UnpublishedPath);
    case S::CheckTag:
      if (token) {
        if (auto *root = named(depth, token); root && !root->live)
          return fail(F::InvalidOperands);
        return Success;
      }
      if (endedAt(value))
        return fail(F::InvalidOperands);
      return Success;
    case S::CheckReceiver:
      // A destructor's receiver whose lifetime ended, or that was moved:
      // the evaluator's destroy() reads it first and reports that read's
      // failure.
      if (!token)
        return endedAt(value) ? fail(F::NonConstantReference) : Success;
      if (auto *root = named(depth, token);
          root && (!root->live || movedOver(*root, value, aux)))
        return fail(F::NonConstantReference);
      return Success;
    case S::CheckValue: {
      // A direct read of a registered local, or a read through a loan or
      // value of storage inside a registered root. A named read gives its
      // byte size, so a moved part fails as well.
      if (token) {
        const bool enclosing = aux & macro_abi::enclosingArray;
        const Word size = aux & ~macro_abi::enclosingArray;
        auto *root = named(depth, token);
        if (root && (!root->live ||
                     (size && (enclosing ? coveredBy(*root, value, size)
                                         : movedOver(*root, value, size)))))
          return fail(F::NonConstantReference);
        return Success;
      }
      // An owner's value in an ended object a replacement's cleanup reads.
      if (aux & macro_abi::replacedObject)
        return endedAt(value) ? fail(F::NonConstantReference) : Success;
      for (auto it = roots.begin(), end = roots.lower_bound(slotRootIds);
           it != end; ++it)
        if (const auto &root = it->second; root.size && value >= root.base &&
                                           value - root.base < root.size &&
                                           !root.live)
          return fail(F::NonConstantReference);
      return Success;
    }
    case macro_abi::Storage::Compare: {
      // Comparing against null does not inspect a referent. Two non-null
      // local pointers require live frames even for an equality check.
      const auto right = p[Third];
      p[Answer] = value == right;
      if (!value || !right)
        return Success;
      if (base(value) < stride && base(right) < stride) {
        const auto same = sameObject(value, right);
        if (!same)
          return fail(F::InvalidOperands);
        p[Answer] = *same;
        return Success;
      }
      // A region designator names its allocation and slot for the whole
      // request, as the evaluator's heap pointers do: comparing one never
      // inspects its referent, even after the allocation is released.
      // A local designator still requires its frame.
      for (const auto id : {value, right})
        if (base(id) < stride && !place(id))
          return fail(F::InvalidOperands);
      return Success;
    }
    case S::ResolveWrite:
    case S::ResolveCleanup:
    case macro_abi::Storage::Resolve: {
      // aux >> 32: the members the access selects below the referent, one
      // count for every caller (procedural_lowering.h, resolveCharges). The
      // evaluator selects them only after the pointer's allocation
      // resolves: charged here with resolveCharges, otherwise the caller
      // charged them already and an early failure refunds them.
      const Word members = aux >> 32;
      const bool designates = aux & macro_abi::resolveDesignator;
      const bool charges = aux & macro_abi::resolveCharges;
      const bool forming = aux & macro_abi::resolveForming;
      // Forming the referent itself (&*p, &p[i]): forming sends no size, so
      // its bit is free there.
      const bool whole = forming && (aux & macro_abi::resolveFormingWhole);
      require(!designates || (operation == S::Resolve && (aux & 1)));
      require(!forming ||
              (operation == S::Resolve && (aux & 1) && !charges &&
               !(aux & UINT32_MAX &
                 ~(macro_abi::resolveForming | macro_abi::resolveDesignator |
                   macro_abi::resolveFormingWhole | 1))));
      require(!whole || (!designates && !(aux >> 32)));
      require(!charges || operation == S::Resolve);
      // A deferred path: a member read's resolve, whose CheckMoved charges
      // the referent's path (movedChargesPath).
      const bool deferPath = aux & macro_abi::resolveDeferPath;
      require(!deferPath || (charges && members && !designates && !forming));
      // A negative index below the referent is never sent while an
      // address is formed (forming resolves an already charged path).
      require(!forming || !(aux & macro_abi::resolveNegative));
      // An access size comes only from a whole referent: alone, or with a
      // designation (1 | resolveDesignator, a payload read through *p), or
      // for a cleanup's resolve beside bit 0 (1 | size << 1: the replaced
      // object's extent after its path was charged); never beside charges,
      // forming, a negative index or a member count. A size that reached a
      // flag bit is refused here (resolveSizeLimit).
      const Word flags = macro_abi::resolveDesignator |
                         macro_abi::resolveCharges | macro_abi::resolveForming |
                         macro_abi::resolveNegative |
                         macro_abi::resolveDeferPath | 1;
      const Word sizeBits = aux & UINT32_MAX & ~flags &
                            ~(whole ? macro_abi::resolveFormingWhole : 0);
      require(!sizeBits ||
              (!(aux & (macro_abi::resolveCharges | macro_abi::resolveForming |
                        macro_abi::resolveNegative |
                        macro_abi::resolveDeferPath | ~Word{UINT32_MAX})) &&
               (operation == S::ResolveCleanup ? !designates
                                               : !(aux & 1) == !designates)));
      // Members already charged, which an early failure returns.
      const Word refund = charges ? 0 : members;
      const auto selectMembers = [&] {
        if (!charges || charge(members))
          return true;
        p[Steps] = p[StepLimit];
        return false;
      };
      // A null pointer: the evaluator fails at the pointer, before
      // selecting any member.
      if (!value) {
        p[Steps] -= std::min(refund, p[Steps]);
        return fail(F::NonConstantReference);
      }
      // The accessed byte size (below): a replaced object's extent.
      const Word size =
          (aux &
           (UINT32_MAX ^ macro_abi::resolveDesignator ^
            macro_abi::resolveCharges ^ macro_abi::resolveForming ^
            macro_abi::resolveNegative) &
           ~(whole ? macro_abi::resolveFormingWhole : 0)) >>
          1;
      if (base(value) >= stride) {
        auto *r = region(value);
        if (!r) {
          p[Steps] -= std::min(refund, p[Steps]);
          return fail(F::NonConstantReference);
        }
        if (!r->element || r->element != type)
          return fail(F::NonConstantReference);
        // One past the last slot: the evaluator fails at the index, before
        // selecting any member.
        if (offset(value) >= r->slots.size()) {
          p[Steps] -= std::min(refund, p[Steps]);
          return fail(F::InvalidOperands);
        }
        if (!selectMembers())
          return fail(F::ResourceLimit, ValueBudget);
        auto &slot = r->slots[offset(value)];
        if (operation == S::ResolveCleanup) {
          // A vacant slot answers its pointer, which only the tag check
          // that fails reads.
          ended = slot ? Ended{} : Ended{value, std::max<Word>(1, size)};
          p[Answer] = slot ? slot->address() : value;
          p[TextSize] = 0; // a slot object is its own root
          return Success;
        }
        // Forming an address through a pointer to a vacant slot checks no
        // lifetime, as for any other ended object: it answers the slot's
        // designator, whose object every use then finds missing
        // (Storage::Derive gives it a slot root that is not live).
        // A negative index below a vacant slot's object (a write's member
        // index, macro_abi::resolveNegative): the evaluator fails at the
        // index, after the same locate, before it finds the object missing.
        if (!slot && !forming && (aux & macro_abi::resolveNegative))
          return fail(F::InvalidOperands);
        if (!slot && !forming)
          return fail(F::NonConstantReference);
        // As for a local's designator (access >> 1 below): a sized read
        // overlapping a moved part of the slot's object fails, a write only
        // inside one.
        const Word accessed =
            (aux &
             (UINT32_MAX ^ macro_abi::resolveDesignator ^
              macro_abi::resolveCharges ^ macro_abi::resolveForming ^
              macro_abi::resolveNegative ^ macro_abi::resolveDeferPath) &
             ~(whole ? macro_abi::resolveFormingWhole : 0)) >>
            1;
        if (slot && accessed && operation != S::ResolveCleanup)
          if (const auto it = slotRoots.find(value);
              it != slotRoots.end() &&
              movedOver(roots.at(it->second), slot->address(), accessed,
                        operation == S::ResolveWrite))
            return fail(F::NonConstantReference);
        // A write of the slot's whole object restores the moved parts it
        // covers, as a write through a local's designator does.
        if (operation == S::ResolveWrite && slot)
          if (const auto id = heapRoot(slot->address(), p[StepLimit]))
            restore(roots.at(id), slot->address(), size);
        // The referent itself is the slot's pointer (a region slot is not an
        // array element: its address re-projects nothing).
        p[Answer] = whole ? value : slot ? slot->address() : value;
        if (designates)
          p[TextSize] = rememberBorrow(value, r->epochs[offset(value)], 0);
        return Success;
      }
      const Word access =
          aux &
          (UINT32_MAX ^ macro_abi::resolveDesignator ^
           macro_abi::resolveCharges ^ macro_abi::resolveForming ^
           macro_abi::resolveNegative ^ macro_abi::resolveDeferPath) &
          ~(whole ? macro_abi::resolveFormingWhole : 0);
      auto it = cells.find(base(value));
      // A designator into an object its owner destroyed: the evaluator
      // finds the released allocation right after the dereference's own
      // step, before selecting any member, and no address is answered.
      if (it != cells.end() && !rootFor(it->second)) {
        p[Steps] -= std::min(refund, p[Steps]);
        return fail(F::NonConstantReference);
      }
      if (charges) {
        if (const auto *e = element(value);
            e && it != cells.end() && e->index >= it->second.count)
          return fail(F::InvalidOperands);
        if (!selectMembers())
          return fail(F::ResourceLimit, ValueBudget);
      }
      // aux 1: an earlier resolve of this access already charged the path.
      if (it == cells.end() || it->second.depth > depth ||
          (operation == S::ResolveWrite && it->second.immutable) ||
          it->second.type != type ||
          (operation != S::ResolveCleanup && !forming && !held(it->second))) {
        // An ended referent in a live frame with a negative index below
        // it: the evaluator fails at the index (macro_abi::resolveNegative).
        const bool negative =
            (aux & macro_abi::resolveNegative) && it != cells.end() &&
            it->second.depth <= depth && it->second.type == type &&
            !(operation == S::ResolveWrite && it->second.immutable);
        p[Failure] = static_cast<Word>(
            negative ? ConstantEvaluationFailure::InvalidOperands
                     : ConstantEvaluationFailure::NonConstantReference);
        return Failed;
      }
      const auto *selected = element(value);
      if (selected && selected->index >= it->second.count) {
        p[Steps] -= std::min(refund, p[Steps]);
        return fail(F::InvalidOperands);
      }
      const Word at = it->second.address +
                      (selected ? selected->index * it->second.width : 0);
      // access >> 1: the accessed byte size (0: a member access checks its
      // own bytes, Storage::CheckMoved). A read overlapping a moved part
      // fails, a write only inside one, before the value's path is charged.
      // A cleanup's resolve fails on none: as in the evaluator, the cleanup
      // charges a moved part and skips it (Storage::CheckWhole).
      auto &root = *rootFor(it->second);
      if ((access >> 1) && operation != S::ResolveCleanup &&
          movedOver(root, at, access >> 1, operation == S::ResolveWrite))
        return fail(F::NonConstantReference);
      // An address formed below a payload node selects its variant: the
      // evaluator projects down to the node, then fails on another one.
      // Forming an address through the pointer checks no variant (and no
      // lifetime, so the tag may belong to an ended object): the guards
      // move to the derived address (Storage::Derive) and run where it is
      // used, and an element of a mismatched array is a plain address
      // (Storage::ArrayElement).
      if (operation != S::ResolveCleanup && !forming)
        if (const auto held = guards.find(base(value)); held != guards.end())
          for (const auto &guard : held->second) {
            std::uint32_t tag;
            std::memcpy(&tag, reinterpret_cast<const void *>(guard.tag),
                        sizeof tag);
            if (tag == guard.variant)
              continue;
            if (!(access & 1) && !charge(guard.length)) {
              p[Steps] = p[StepLimit];
              return fail(F::ResourceLimit, ValueBudget);
            }
            return fail(F::InvalidOperands);
          }
      // The evaluator projects a replaced object's path when its cleanup
      // reads the tag, which fails for an ended object (Storage::CheckTag):
      // the cleanup charges that path, not the resolve.
      const bool lapsed = operation == S::ResolveCleanup && !held(it->second);
      if (!(access & 1) && !deferPath && operation != S::ResolveCleanup &&
          !charge(offset(it->second.length))) {
        p[Steps] = p[StepLimit];
        return fail(F::ResourceLimit, ValueBudget);
      }
      // The referent itself: the evaluator's AddressOf projects an element
      // pointer's array again, from current storage, and the address is the
      // element, or a plain address where that projection runs out. Any
      // other pointer is its own address.
      if (whole) {
        // A plain address at an element: its array, as when it was formed.
        const auto formed = plainElements.find(value);
        if (!selected && (formed == plainElements.end() ||
                          !cells.contains(formed->second.array))) {
          p[Answer] = value;
          return Success;
        }
        const auto e = selected
                           ? PlainElement{selected->cell, selected->index,
                                          it->second.count, it->second.width}
                           : formed->second;
        const auto plain = projectArray(e.array);
        if (plain && !*plain)
          return fail(F::ResourceLimit, AddressBudget);
        if (plain) {
          p[Answer] = selected
                          ? plainElement(e.array, e.index, e.count, e.width)
                          : value;
          return Success;
        }
        shape(e.array, e.count, e.width);
        p[Answer] = designate(e.array, e.index, p[StepLimit]);
        return Success;
      }
      p[Answer] = at;
      // The referent's designator: the path its address was formed with,
      // checked against the object's generation wherever it is used.
      if (designates)
        p[TextSize] =
            rememberBorrow(it->first, it->second.generation, it->second.length);
      if (operation == S::ResolveCleanup) {
        ended = lapsed ? Ended{at, std::max<Word>(1, access >> 1)} : Ended{};
        // The cleanup's path is the pointer's designator: the evaluator's
        // projections inside the object extend it, and its writes rebuild
        // the aggregates enclosing it.
        p[TextSize] = it->second.length;
      }
      if (operation == S::ResolveWrite) {
        ended = {};
        // The write restores the moved parts it covers.
        restore(root, at, access >> 1);
        return rebuild(it->second.length);
      }
      return Success;
    }
    case S::HolderCopy: {
      const auto *table = reinterpret_cast<const Word *>(type);
      require(value && table);
      const Word size = table[0], align = table[1];
      require(align && !(align & (align - 1)) && align <= 64);
      // One copy of each constant, whose bytes are all in the image, which
      // is itself at most maxBytes.
      take(size);
      auto &memory = holderMemory.emplace_back(
          std::make_unique<std::byte[]>(size + align));
      auto base = reinterpret_cast<uintptr_t>(memory.get());
      base = (base + align - 1) & ~uintptr_t(align - 1);
      std::memcpy(reinterpret_cast<void *>(base),
                  reinterpret_cast<const void *>(value), size);
      holders.push_back({Word(base), size, table});
      p[Answer] = base;
      return Success;
    }
    case S::ConstantUse:
      return useConstant(value, type);
    case S::ChargeRead: {
      // Holders are few; the latest registration of an address wins.
      const Holder *holder = nullptr;
      for (const auto &h : holders)
        if (value >= h.base && value - h.base < h.size)
          holder = &h;
      if (!holder)
        return Success;
      const Word *t = holder->table;
      const Word count = t[2], at = value - holder->base;
      const Word *entries = t + macro_abi::holderHeader;
      const Word *targets = entries + count * macro_abi::holderEntry;
      Word low = 0, high = count;
      while (low < high) {
        const Word mid = (low + high) / 2;
        const Word *e = entries + mid * macro_abi::holderEntry;
        if (e[0] < at || (e[0] == at && e[1] < type))
          low = mid + 1;
        else
          high = mid;
      }
      const Word *e = entries + low * macro_abi::holderEntry;
      if (low == count || e[0] != at || e[1] != type)
        return Success;
      require(p[Scratch]);
      auto *scratch = reinterpret_cast<Word *>(p[Scratch]);
      if (!charge(e[2])) {
        p[Steps] = p[StepLimit];
        return fail(F::ResourceLimit, ValueBudget);
      }
      for (Word i = e[3]; i < e[4]; ++i) {
        const Word *target = targets + i * macro_abi::holderTarget;
        if (scratch[target[0]])
          continue;
        scratch[target[0]] = 1;
        if (const auto status = useConstant(target[2], target[1]);
            status != Success)
          return status;
      }
      return Success;
    }
    case macro_abi::Storage::Retire: {
      // A fresh initialization of a registered local begins a new object.
      if (auto *root = named(depth, token)) {
        root->live = true;
        renew(rootIds.at(rootKey(depth, token, 0)));
      }
      return Success;
    }
    case macro_abi::Storage::Leave:
      // Slot roots have no frame (depth 0): only leaving every frame ends
      // them.
      for (auto it = roots.begin(),
                end = depth ? roots.lower_bound(slotRootIds) : roots.end();
           it != end;)
        if (it->second.depth >= depth) {
          forget(it->first);
          it = roots.erase(it);
        } else
          ++it;
      if (!depth) {
        slotRoots.clear();
        retired.clear();
        // Every object the request made has ended, so each record must have
        // been used by its object's cleanup or dropped with its storage.
        if (validatingServices() && !wholes.empty())
          throw std::logic_error("a moved object's record outlived it");
        wholes.clear();
      }
      for (auto it = rootIds.begin(); it != rootIds.end();)
        if (!roots.contains(it->second))
          it = rootIds.erase(it);
        else
          ++it;
      for (auto it = cells.begin(); it != cells.end();)
        if (it->second.depth >= depth) {
          // An element designator keeps its index in `elements`, whose
          // cell no longer resolves; nothing can designate it again.
          elementIds.erase(elementIds.lower_bound({it->first, 0}),
                           elementIds.lower_bound({it->first + 1, 0}));
          adopted.erase(it->first);
          plainElements.erase(it->first);
          guards.erase(it->first);
          it = cells.erase(it);
        } else
          ++it;
      return Success;
    }
    throw std::runtime_error("invalid procedural storage service");
  }
};

// Only the new prefix of the derivation travels with each query. Its final
// edge is pending and must be a snapshot operation. The parent derives the
// arguments from previously admitted leaves, never from arbitrary paths.
struct Invocation {
  Graph &graph;
  Response &out;
  const Exchange &exchange;
  Word sent = 0;
  std::string binding;
  bool invalid = false;
  RequestStorage locals{};
  // The bytes of the derivation so far (maxDerivation).
  Word transferred = 0;
  // The host check that failed while serving the image, if any.
  std::string failedCheck;
  // The native limit the request would have passed, if any.
  std::string limit;
  Edge query(Edge e) {
    require(exchange && e.before > graph.steps &&
            e.before <= graph.q.input.steps &&
            graph.failure.failure == ConstantEvaluationFailure::None);
    if (binding.empty())
      binding = digest(graph.q.encode());
    Writer w;
    w.put(protocol);
    w.text(binding);
    w.text(out.receipt);
    w.put(sent);
    w.put(out.edges.size() - sent);
    for (; sent < out.edges.size(); ++sent)
      writeEdge(w, out.edges[sent]);
    writeEdge(w, e);
    ++sent;
    auto bytes = exchange(w.bytes);
    Reader r{bytes};
    require(r.get() == protocol && r.text() == digest(w.bytes));
    out.receipt = digest(bytes);
    auto observations = r.get();
    require(observations >= out.observations &&
            observations <= MacroInputAccess::observationLimit);
    out.observations = observations;
    e.answer = r.get();
    e.after = r.get();
    require(e.after >= e.before && e.after <= graph.q.input.steps);
    graph.steps = e.after;
    auto failed = r.get();
    const auto &site = graph.site(e.site);
    if (failed) {
      // Checking a path or alias charges its bytes before the lookup.
      // Propagate a refused bulk charge without redoing the read. The
      // parent retains the exact exhausted limit in its validated prefix.
      require(!e.answer &&
              (failed == static_cast<Word>(
                             ConstantEvaluationFailure::InvalidOperands) ||
               failed == static_cast<Word>(
                             ConstantEvaluationFailure::ResourceLimit)));
      graph.failure.failure = static_cast<ConstantEvaluationFailure>(failed);
      graph.failure.detail = r.text();
    } else if (site.kind == IntrinsicKind::MacroRead) {
      auto found = r.get();
      require(found <= 1);
      procedural::MacroFileValue file;
      file.path = graph.textAt(e.second);
      if (found) {
        file.read.status = MacroFileRead::Status::Found;
        auto previous = r.get();
        file.read.contents =
            previous ? graph.get<File>(previous)->read.contents
                     : std::make_shared<const std::string>(r.text());
        require(file.read.contents &&
                file.read.contents->size() <= MacroInputSnapshot::fileLimit);
      }
      require(graph.add(std::make_shared<const procedural::MacroFileValue>(
                  std::move(file))) == e.answer);
    } else if (site.kind == IntrinsicKind::MacroHasDependency) {
      require(e.answer <= 1);
    } else {
      auto package = std::make_shared<MacroPackage>();
      package->name = r.text();
      require(graph.add(procedural::MacroPackageValue{std::move(package)}) ==
              e.answer);
    }
    require(r.bytes.empty());
    return e;
  }
  static thread_local Invocation *active;
  static uint32_t dispatch(uint64_t *p, uint64_t size) noexcept {
    auto *s = active;
    if (!s)
      return Invalid;
    if (s->out.packet.data() != p || size != SyntaxWords) {
      s->invalid = true;
      s->failedCheck = "a service call named another packet";
      return Invalid;
    }
    try {
      auto &g = s->graph;
      auto &edges = s->out.edges;
      require(p[Version] == macro_abi::entryVersion(g.q.scratch != 0) &&
              p[RequestIdentity] == g.q.id && p[Generation] == g.q.generation &&
              p[Depth] < p[DepthLimit] && p[DepthLimit] == g.q.depth &&
              p[Steps] <= p[StepLimit] && p[StepLimit] == g.q.input.steps);
      if (!p[ServiceSite])
        return s->locals.invoke(p);
      withinDerivation(edges.size() < maxEdges, "number", edges.size() + 1,
                       maxEdges);
      const auto &site = g.site(p[ServiceSite]);
      auto sig = procedural::serviceSignature(site.kind);
      for (unsigned i = 0; i < site.arity; ++i)
        if (sig.parameters[i] == procedural::Slot::Text)
          p[First + i] = g.lookup(p[First + i], p[TextSize]);
      std::string bytes;
      if (site.kind == IntrinsicKind::TextViewFromAddress) {
        const auto pointer = p[First], count = p[Second];
        p[First] = count;
        p[Second] = 0;
        if (count <= INT64_MAX && count <= p[StepLimit] - p[Steps]) {
          auto failure = s->locals.characters(pointer, count, bytes);
          p[Second] = static_cast<Word>(failure);
          if (failure != ConstantEvaluationFailure::None)
            bytes.clear();
        }
      }
      const Word sending = s->transferred + 64 + bytes.size();
      withinDerivation(sending <= maxDerivation,
                       "take this many bytes to send:", sending, maxDerivation);
      s->transferred = sending;
      auto e = external(g, p[ServiceSite])
                   ? s->query({p[ServiceSite], p[First], p[Second], p[Third],
                               p[Steps], 0, 0})
                   : g.derive(p[ServiceSite], p[First], p[Second], p[Third],
                              p[Steps], std::move(bytes));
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
    } catch (const NativeLimit &e) {
      s->invalid = true;
      s->limit = e.what();
      return Invalid;
    } catch (const std::bad_alloc &) {
      // The system refused memory. The request ends here, as for its own
      // objects (memoryRefused).
      s->invalid = true;
      s->limit = "the system refused memory for its bookkeeping";
      return Invalid;
    } catch (const std::exception &e) {
      s->invalid = true;
      s->failedCheck = e.what();
      return Invalid;
    } catch (...) {
      s->invalid = true;
      s->failedCheck = "unknown host failure";
      return Invalid;
    }
  }
};
thread_local Invocation *Invocation::active = nullptr;
// A served request's own checks once the image returned.
Response finishServed(Graph &graph, Response &out, Invocation &ctx) {
  auto &p = out.packet;
  if (out.status == Success) {
    require(ctx.locals.cells.empty() && ctx.locals.identities.empty() &&
            ctx.locals.arrays.empty());
    if (!ctx.locals.regions.empty() ||
        std::ranges::any_of(ctx.locals.owners, [](const auto &item) {
          return item.second.units != 0;
        })) {
      // Like the reference evaluator, reject escaped allocations after
      // a normal return. No more specific source failure may be displaced.
      out.status = Failed;
      p[Result] = 0;
      p[Failure] =
          static_cast<Word>(ConstantEvaluationFailure::UnsupportedExpression);
    } else {
      (void)graph.arena.seal(graph.get<SyntaxExpression>(p[Result]));
      // Each checked push writes its nonzero frame in the next initially
      // zero caller slot. A pop leaves that slot written. beginCleanup
      // marks the same slot even if it never calls a destructor. Never
      // send inactive frames (or their contents) to the compiler.
      require(p[DepthLimit] && p[DepthLimit] == graph.q.depth);
      out.peakDepth = 1;
      while (out.peakDepth <= p[DepthLimit] &&
             p[SyntaxWords + 3 * (out.peakDepth - 1)])
        ++out.peakDepth;
      require(out.peakDepth <= p[DepthLimit]);
    }
  }
  out.storage = *graph.used;
  return out;
}
// The entry's stack: room for every frame a request may count
// (macro_abi::stackLimit), then for the entry itself and the host service the
// deepest body calls. Such a service is checking code of the compiler, whose
// deepest recursion is the parser's over syntax-depth nested groups; it is
// not counted, and serviceStack is far more than it uses (procedural_limits
// tests both). The same size for every request and host. Pages cost memory
// only where touched. The guard page below is a net: reaching it is a defect,
// reported as a worker that died.
constexpr std::size_t serviceStack = std::size_t{64} << 20;
struct EntryCall {
  Entry entry;
  Packet &packet;
  Invocation &context;
  bool fill;
  std::uint32_t status = Invalid;
};
// Fills stack below the caller with a pattern, so an image that read stack it
// did not write would see the pattern, not zeros (validation mode only).
[[gnu::noinline]] void scribbleStack() {
  volatile unsigned char area[256 * 1024];
  for (auto &byte : area)
    byte = 0xa5;
}
void *runEntry(void *raw) {
  auto &call = *static_cast<EntryCall *>(raw);
  if (call.fill)
    scribbleStack();
  Invocation::active = &call.context;
  call.status = call.entry(call.packet.data(), call.packet.size());
  Invocation::active = nullptr;
  return nullptr;
}
// Whether the entry ran: false when the system gave no stack.
bool onEntryStack(EntryCall &call) {
#if defined(__APPLE__) || defined(__linux__)
  pthread_attr_t attributes;
  if (pthread_attr_init(&attributes))
    return false;
  pthread_t thread;
  const bool started =
      !pthread_attr_setstacksize(&attributes, stackLimit + serviceStack) &&
      !pthread_create(&thread, &attributes, runEntry, &call);
  pthread_attr_destroy(&attributes);
  if (started)
    require(!pthread_join(thread, nullptr));
  return started;
#else
  runEntry(&call);
  return true;
#endif
}
} // namespace
Response execute(const Request &q, Entry entry, const Exchange &exchange,
                 bool fillStack) {
  Graph graph(q);
  Response out;
  auto &p = out.packet;
  require(q.depth <= maxSyntaxDepth());
  p.resize(syntaxWords(q.depth));
  p[Version] = macro_abi::entryVersion(q.scratch != 0);
  p[Input] = graph.input;
  p[StepLimit] = q.input.steps;
  p[DepthLimit] = q.depth;
  p[RequestIdentity] = q.id;
  p[Generation] = q.generation;
  p[Callback] =
      reinterpret_cast<uintptr_t>(static_cast<Service>(&Invocation::dispatch));
  // Request-owned scratch: zeroed, its word count first. Released when the
  // request ends, whatever the outcome.
  std::unique_ptr<Word[]> scratch;
  if (q.scratch) {
    scratch.reset(new (std::nothrow) Word[q.scratch + 1]());
    if (!scratch) {
      Response refused;
      refused.packet = p;
      refused.status = Invalid;
      refused.error = std::string(invalidHostResponse) +
                      ": the request's scratch could not be allocated";
      return refused;
    }
    scratch[0] = q.scratch;
    p[Scratch] = reinterpret_cast<uintptr_t>(scratch.get());
  }
  Invocation ctx{graph, out, exchange, 0, {}};
  require(!Invocation::active && entry);
  const auto initial = p;
  EntryCall call{entry, p, ctx, fillStack};
  const bool ran = onEntryStack(call);
  out.status = call.status;
  // An entry that refused before taking the host's block leaves it named.
  if (scratch && p[Scratch] == reinterpret_cast<uintptr_t>(scratch.get()))
    p[Scratch] = 0;
  // A failed host check answers the compiler with that check through the
  // protocol: the worker does not exit. Only the request's own packet, no
  // edges or storage, goes back with it.
  const auto served = [&](std::string check) {
    Response invalid;
    invalid.packet = initial;
    invalid.status = Invalid;
    invalid.error = std::string(invalidHostResponse) + ": " + check;
    return invalid;
  };
  // A native limit: the same reply on every host and worker, never a result.
  const auto limited = [&](const std::string &limit) {
    Response refused;
    refused.packet = initial;
    refused.status = Invalid;
    refused.error = std::string(nativeLimitResponse) + limit;
    return refused;
  };
  if (!ran)
    return limited("the system refused its native stack");
  if (!ctx.limit.empty())
    return limited(ctx.limit);
  if (out.status == Failed && !ctx.invalid && p[StackBytes] & stackExhausted)
    return limited("its nested calls need " +
                   std::to_string(p[StackBytes] ^ stackExhausted) +
                   " bytes of stack; the native engine allows at most " +
                   std::to_string(stackLimit));
  if (ctx.invalid)
    return served(ctx.failedCheck);
  if (p[Scratch])
    return served("the image left its scratch word set");
  try {
    return finishServed(graph, out, ctx);
  } catch (const std::exception &e) {
    return served(e.what());
  }
}
MirProceduralEvaluation validate(const ProceduralLowering &plan,
                                 MirProceduralRequest &r, const Request &q,
                                 const Response &out) {
  return InputBroker(plan, r, q).finish(out);
}

struct InputBroker::State {
  const ProceduralLowering &plan;
  MirProceduralRequest &caller;
  Graph graph;
  MacroInputAccess access;
  std::set<MacroHostInput> pending;
  std::vector<Edge> prefix;
  std::map<const std::string *, Word> issued;
  std::string binding, receipt;
  State(const ProceduralLowering &plan, MirProceduralRequest &r,
        const Request &q)
      : plan(plan), caller(r),
        graph(q, ProceduralTransport::trace(r.arena), r.cancelled) {
    require(plan.unit().grammar() == q.grammar &&
            plan.literals() == q.literals &&
            std::ranges::equal(plan.services(), q.sites));
    require(plan.isMacro() && plan.symbol() == q.symbol && q.id &&
            q.generation && q.generation < (Word(1) << 40) &&
            q.input.steps < UINT64_MAX);
    if (r.inputs) {
      access = *r.inputs;
      access.pending = &pending;
      graph.inputs = &access;
    }
  }
  void check() {
    if (caller.cancelled && caller.cancelled())
      throw SyntaxError("Syntax request cancelled.");
  }
  // Fingerprint exactly the snapshot services used, in order. Node indices
  // alone cannot distinguish two files (or two packages) at the same index.
  std::map<const std::string *, std::string> hashes;
  std::string observation(const Edge &e) {
    const auto kind = graph.site(e.site).kind;
    Writer w;
    w.put(static_cast<Word>(kind));
    if (!e.answer && kind != IntrinsicKind::MacroHasDependency) {
      // No capability was granted. A failed lookup is checked again on
      // replay, including its failure code, detail and charges.
      w.text(graph.failure.detail);
    } else if (kind == IntrinsicKind::MacroRead) {
      auto &file = *graph.get<File>(e.answer);
      const auto &read = file.read;
      w.text(
          graph.get<procedural::MacroPackageValue>(e.first).package->identity);
      w.text(file.path);
      w.put(static_cast<Word>(read.status));
      w.text(read.hostPath.string());
      if (read.contents) {
        auto [it, first] = hashes.try_emplace(read.contents.get());
        if (first)
          it->second = digest(*read.contents);
        w.text(it->second);
      }
    } else if (kind == IntrinsicKind::MacroHasDependency) {
      w.put(e.answer);
    } else {
      auto package = graph.get<procedural::MacroPackageValue>(e.answer).package;
      w.text(package->identity);
      w.text(package->name);
    }
    return digest(w.bytes);
  }
  void replay(const Edge &e) {
    require(!external(graph, e.site) &&
            graph.derive(e.site, e.first, e.second, e.third, e.before,
                         e.bytes) == e);
  }
  std::string answer(std::string_view bytes) {
    check();
    if (binding.empty())
      binding = digest(graph.q.encode());
    Reader r{bytes};
    require(bytes.size() <= maxBytes && r.get() == protocol &&
            r.text() == binding && r.text() == receipt &&
            r.get() == prefix.size());
    const auto count = r.get();
    require(count < maxEdges - prefix.size() &&
            r.bytes.size() >= (count + 1) * 64);
    for (Word i = 0; i < count; ++i) {
      auto e = readEdge(r);
      replay(e);
      prefix.push_back(e);
    }
    auto e = readEdge(r);
    require(r.bytes.empty() && e.bytes.empty() && external(graph, e.site) &&
            !e.answer && !e.after);
    check();
    e = graph.derive(e.site, e.first, e.second, e.third, e.before);
    check();
    prefix.push_back(e);
    Writer w;
    w.put(protocol);
    w.text(digest(bytes));
    w.put(access.observations.size());
    w.put(e.answer);
    w.put(e.after);
    w.put(static_cast<Word>(graph.failure.failure));
    const auto kind = graph.site(e.site).kind;
    if (graph.failure.failure != ConstantEvaluationFailure::None) {
      w.text(graph.failure.detail);
    } else if (kind == IntrinsicKind::MacroRead) {
      const auto &read = graph.get<File>(e.answer)->read;
      bool found = read.status == MacroFileRead::Status::Found;
      w.put(found);
      if (found) {
        require(read.contents &&
                read.contents->size() <= MacroInputSnapshot::fileLimit);
        auto [it, first] = issued.emplace(read.contents.get(), e.answer);
        w.put(first ? 0 : it->second);
        if (first)
          w.text(*read.contents);
      }
    } else if (kind != IntrinsicKind::MacroHasDependency) {
      w.text(graph.get<procedural::MacroPackageValue>(e.answer).package->name);
    }
    receipt = digest(w.bytes);
    return std::move(w.bytes);
  }
};
InputBroker::InputBroker(const ProceduralLowering &plan,
                         MirProceduralRequest &r, const Request &q)
    : state(std::make_unique<State>(plan, r, q)) {}
InputBroker::~InputBroker() = default;
std::string InputBroker::answer(std::string_view bytes) {
  require(bool(state));
  // An interrupted or invalid exchange consumes the transaction.
  auto s = std::move(state);
  auto reply = s->answer(bytes);
  state = std::move(s);
  return reply;
}
bool InputBroker::prepareReplay(const Response &out,
                                std::string_view observations) {
  require(bool(state) && state->prefix.empty());
  auto pending = std::move(state);
  auto &s = *pending;
  s.receipt = observations.empty() ? std::string{} : digest(observations);
  if (s.receipt != out.receipt)
    return false;
  // Rebuild only with this invocation's origins, contexts and snapshot.
  // Stop at the first changed observation, before deriving a later path.
  for (const auto &e : out.edges) {
    s.check();
    if (s.graph.derive(e.site, e.first, e.second, e.third, e.before, e.bytes) !=
        e)
      return false;
    if (external(s.graph, e.site)) {
      if (observations.size() < 64 ||
          observations.substr(0, 64) != s.observation(e))
        return false;
      observations.remove_prefix(64);
    }
    s.prefix.push_back(e);
  }
  if (!observations.empty() || !sameBudget(*s.graph.used, out.storage) ||
      s.graph.failure.detail != out.error)
    return false;
  // The authenticated replay record binds the entire observation list.
  // A nonempty receipt also tells finish to commit this transaction's reads.
  state = std::move(pending);
  return true;
}

MirProceduralEvaluation InputBroker::finish(const Response &out,
                                            std::string *observations) {
  require(bool(state));
  auto s = std::move(state);
  auto &plan = s->plan;
  auto &r = s->caller;
  auto &graph = s->graph;
  const auto &q = graph.q;
  const auto &p = out.packet;
  require(q.depth <= maxSyntaxDepth() && p.size() == syntaxWords(q.depth) &&
          (out.status == Success || out.status == Failed) &&
          p[Version] == macro_abi::entryVersion(q.scratch != 0) &&
          p[Invocations] == 1 && p[RequestIdentity] == q.id &&
          p[Generation] == q.generation && p[StepLimit] == q.input.steps &&
          p[DepthLimit] == q.depth && p[Steps] <= q.input.steps + 1 &&
          p[Depth] <= q.depth && out.edges.size() <= maxEdges &&
          (out.status == Success ? out.peakDepth && out.peakDepth <= q.depth
                                 : !out.peakDepth));
  if (r.cancelled && r.cancelled())
    throw SyntaxError("Syntax request cancelled.");
  // Validate backwards references, syntax work and failure ordering in
  // scratch storage. Only caller data can supply bindings and source maps.
  require(graph.input == p[Input] && out.receipt == s->receipt &&
          out.observations ==
              (s->receipt.empty() ? 0 : s->access.observations.size()) &&
          out.edges.size() >= s->prefix.size() &&
          std::equal(s->prefix.begin(), s->prefix.end(), out.edges.begin()));
  for (auto &e : std::span(out.edges).subspan(s->prefix.size()))
    s->replay(e);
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
    origin.body = plan.address(site.owner);
    origin.function =
        origin.body.kind == MirBodyKind::Function ? origin.body.owner : 0;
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
    result.callHeadroom = q.depth - out.peakDepth;
  } else {
    if (!p[Owner] && !p[Depth] && !p[Block] && !p[Instruction] && !p[Detail] &&
        !p[Site] && !p[Result] &&
        p[Failure] == static_cast<Word>(
                          ConstantEvaluationFailure::UnsupportedExpression)) {
      require(p[Steps] && p[Steps] <= p[StepLimit] && q.depth &&
              std::ranges::any_of(plan.bodies(), [&](auto id) {
                for (auto &block : findMirBody(plan.mir(), id)->blocks)
                  for (auto &op : block.instructions)
                    if (op.intrinsic == IntrinsicKind::ConstantAllocate ||
                        op.intrinsic == IntrinsicKind::AllocateUniqueOwner)
                      return true;
                return false;
              }));
      result.execution.failure =
          ConstantEvaluationFailure::UnsupportedExpression;
      result.execution.detail = "Every constant allocation must be destroyed "
                                "before constant evaluation finishes.";
    } else {
      // Which budget or refusal the worker named; tests assert it occurs.
      if (std::getenv("GTI_TRACE_MACRO_UNITS"))
        std::fprintf(
            stderr, "macro-native-failure failure=%llu detail=%llu site=%llu\n",
            static_cast<unsigned long long>(p[Failure]),
            static_cast<unsigned long long>(p[Detail]),
            static_cast<unsigned long long>(p[Site]));
      result.execution = decodeProceduralFailure(plan, p);
    }
  }
  if (auto index = p[NativeLayout]) {
    const auto &facts = plan.unit().objectLayouts();
    require(index <= facts.size() && facts[index - 1].native &&
            facts[index - 1].object && facts[index - 1].object->valid &&
            p[Steps]);
    result.nativeObjectLayout = true;
  }
  if (observations) {
    for (const auto &edge : s->prefix)
      if (external(graph, edge.site))
        observations->append(s->observation(edge));
  }
  result.execution.steps = p[Steps];
  if (r.cancelled && r.cancelled())
    throw SyntaxError("Syntax request cancelled.");
  if (result.expression)
    graph.rebind(*result.expression, r.arena);
  ProceduralTransport::publish(r, q.input, out.storage);
  if (r.inputs && !s->receipt.empty()) {
    if (!s->pending.empty())
      s->access.snapshot->commit(std::move(s->pending));
    r.inputs->observations = std::move(s->access.observations);
  }
  return result;
}
} // namespace lang::driver::worker
