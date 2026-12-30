#pragma once
#include "../compiler/staged_dependency_results.h"
#include "../compiler/verified_macro_unit.h"
#include "procedural_library.h"
#include <cstdint>
#include <source_location>

namespace lang {
struct ProceduralTransport {
  static StagedExpansion snapshot(MirProceduralRequest &);
  static SyntaxLimits limits(const SyntaxArena &a) { return a.limits_; }
  static auto trace(const SyntaxArena &a) { return a.expansionTrace_; }
  static uint32_t fresh(SyntaxArena &a) { return a.freshContext_(); }
  static void publish(MirProceduralRequest &, const StagedExpansion &,
                      SyntaxBudget);
};
} // namespace lang
namespace lang::driver::worker {
using Word = uint64_t;
// maxEdges: the service calls of one request. A power of two, so that 20 bits
// number every value they make (Graph), and as many as fit in a frame at 64
// bytes each with room for the packet and text.
inline constexpr Word protocol = 7, maxBytes = 32 * 1024 * 1024,
                      maxEdges = Word{1} << 18;
static_assert(2 * maxEdges < (Word{1} << 20) &&
              maxEdges * 64 < maxBytes / 2 + 1);
using Packet = std::vector<Word>;
using ServiceDescriptor = ProceduralLowering::ServiceSite;
// A failed check throws an error naming it by its source position.
void require(bool, std::source_location = std::source_location::current());
// The message a worker's reply carries when one of the host's own checks
// failed while serving the image (Response status Invalid).
inline constexpr std::string_view invalidHostResponse =
    "invalid procedural host response";
// Before the text of a native limit the request would have passed, or of
// memory the system refused it (also status Invalid): the macro has no native
// result. Reported as ProceduralHostUnavailable, never stored.
inline constexpr std::string_view nativeLimitResponse = "native limit: ";
std::string digest(std::string_view);
struct Request {
  Word id, generation, depth;
  SyntaxLimits limits;
  StagedExpansion input;
  std::string symbol, image;
  SyntaxCategory grammar = SyntaxCategory::Tokens;
  std::vector<std::string> literals;
  std::vector<ServiceDescriptor> sites;
  // Words of request-owned scratch the entry takes from the host: zero
  // when its scratch is on its own stack (macro_abi::stackScratchWords).
  Word scratch = 0;
  std::string encode() const;
  static Request decode(std::string_view);
};
struct Edge {
  Word site, first, second, third, before, answer, after;
  // Only a checked text construction may carry an owned byte string.
  std::string bytes{};
  bool operator==(const Edge &) const = default;
};
struct Response {
  Word status = 0;
  Word observations = 0;
  std::string receipt;
  Packet packet = Packet(macro_abi::SyntaxWords);
  SyntaxBudget storage;
  std::vector<Edge> edges;
  std::string error;
  // Inclusive of the root and implicit cleanup levels. Zero on failure.
  Word peakDepth = 0;
  std::string encode(std::string_view binding) const;
  static Response decode(std::string_view, std::string_view binding);
};
// The compiler's side: a reply whose status is Invalid ends the request
// with the failed check it names.
void requireServedHost(const Response &);
struct Inspection {
  std::string ir, object, library;
  Request request{};
  Response response;
  std::vector<std::string> queries;
  // How long the worker exchange may take (a unit witness shortens it).
  std::chrono::nanoseconds deadline = std::chrono::seconds(30);
};
// Classify how a worker that has not answered ended, from its wait status.
// A clean exit returns. SIGKILL or SIGTERM (sent from outside, including the
// deadline kill) throws ProceduralHostUnavailable. A nonzero exit or any
// other signal is a fault of the image or the host and throws a termination
// naming it.
void requireWorkerExit(int waitStatus);
MirProceduralEvaluation inspect(std::shared_ptr<const VerifiedMacroUnit>,
                                MirProceduralRequest &, size_t, size_t,
                                Inspection &);
// One request through the worker engine as configured (resident or not), as
// the installed executor runs it, for tests.
MirProceduralEvaluation runProcedural(std::shared_ptr<const VerifiedMacroUnit>,
                                      MirProceduralRequest &, size_t, size_t);
// Tests: one resident worker loads each image (bytes, entry symbol) in turn,
// each from its own new file, and runs `request` on it; the earlier image is
// unloaded first when `unloadBetween`, and otherwise stays loaded.
std::vector<Response>
residentProbe(const std::vector<std::pair<std::string, std::string>> &images,
              Request request, bool unloadBetween);
// Totals of this process's resident host since it started.
struct ResidentCounters {
  std::uint64_t produced, compilations, loads, hits, executions, evictions,
      retries, starts, retirements, unloads;
};
ResidentCounters residentCounters();
// Tests: the resident memory of each live resident worker, in bytes.
std::vector<std::uint64_t> residentWorkerMemory();
// Tests: called once, in the next resident request after its request frame
// is sent, with the worker's pid. It may block (that worker stays busy) or
// kill the worker, and returns whether it killed it.
void holdResidentForTest(std::function<bool(int)> hold);
// Tests: called once by the next request that finds its image ready, between
// its lookup and taking the image.
void holdResidentLookupForTest(std::function<void()> hold);
// Tests: called once by the next request that prepares a macro unit's plan,
// while it has the turn and others may wait for it.
void holdPreparationForTest(std::function<void()> hold);
// Plans prepared by this process, and the units it keeps one for.
struct PreparationCounters {
  std::uint64_t made, kept;
};
PreparationCounters preparationCounters();
// Tests: hold every resident compilation (after configureResidentForTest).
void delayResidentCompilationForTest(unsigned milliseconds);
// Tests: empty the resident host (no request may be running) and select a
// mode (0 off, 1 on, 2 compare) and limits; idle expiry off.
void configureResidentForTest(int mode, unsigned workers, unsigned libraries,
                              std::uint64_t bytes = std::uint64_t(256) << 20);
using Exchange = std::function<std::string(std::string_view)>;
// Runs the entry on a stack of its own. fillStack: first fill part of it with
// a pattern (validation).
Response execute(const Request &, macro_abi::Entry, const Exchange & = {},
                 bool fillStack = false);

class InputBroker {
  struct State;
  std::unique_ptr<State> state;

public:
  InputBroker(const ProceduralLowering &, MirProceduralRequest &,
              const Request &);
  ~InputBroker();
  std::string answer(std::string_view);
  // A replay is validated in a fresh scratch graph before finish() may
  // publish any syntax, charges or tracked inputs.
  bool prepareReplay(const Response &, std::string_view observations);
  MirProceduralEvaluation finish(const Response &,
                                 std::string *observations = nullptr);
};
MirProceduralEvaluation validate(const ProceduralLowering &,
                                 MirProceduralRequest &, const Request &,
                                 const Response &);
void verifyImage(std::string_view bytes, std::string_view symbol);
// Parts of verifyImage, for images of either host format: what an ELF
// image asks of the loader, and a Mach-O image's chained-fixups blob.
void verifyElfLoad(std::string_view bytes, std::uint16_t machine);
void verifyChainedFixups(std::string_view blob);
// After a load: the loader mapped exactly these verified bytes at `base`
// (dladdr's dli_fbase), compared by content in every segment that is not
// writable. Throws otherwise.
void verifyMapped(const void *base, std::string_view bytes);
// Whether the storage service checks its own invariants at the end of each
// request: under GTI_COMPILER_VALIDATION, which a worker cannot read (it
// starts with an empty environment), so its compiler passes it on in the
// worker's mode argument. It changes no product, key or saved record.
bool validatingServices();
void validateServices();
} // namespace lang::driver::worker
