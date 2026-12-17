#pragma once
#include "../compiler/staged_dependency_results.h"
#include "../compiler/verified_macro_unit.h"
#include "procedural_library.h"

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
inline constexpr Word protocol = 5, maxBytes = 32 * 1024 * 1024,
                      maxEdges = 131072;
using Packet = std::vector<Word>;
using ServiceDescriptor = ProceduralLowering::ServiceSite;
void require(bool);
std::string digest(std::string_view);
struct Request {
  Word id, generation, depth;
  SyntaxLimits limits;
  StagedExpansion input;
  std::string symbol, image;
  SyntaxCategory grammar = SyntaxCategory::Tokens;
  std::vector<std::string> literals;
  std::vector<ServiceDescriptor> sites;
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
  std::string encode(std::string_view binding) const;
  static Response decode(std::string_view, std::string_view binding);
};
struct Inspection {
  std::string ir, object, library;
  Request request{};
  Response response;
  std::vector<std::string> queries;
};
MirProceduralEvaluation inspect(std::shared_ptr<const VerifiedMacroUnit>,
                                MirProceduralRequest &, size_t, size_t,
                                Inspection &);
using Exchange = std::function<std::string(std::string_view)>;
Response execute(const Request &, macro_abi::Entry, const Exchange & = {});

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
} // namespace lang::driver::worker
