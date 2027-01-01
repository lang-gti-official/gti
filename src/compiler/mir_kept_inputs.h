#pragma once

#include "mir_carrier_flow.h"

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>

namespace lang::mir_detail {

struct BodyAnswers;

// Whether a callee may keep what one of its inputs holds in storage that no
// store summary names, such as storage it reaches through a raw pointer. Every
// callee kind is followed by the same rule: functions, constructors,
// destructors, lambdas and the overrides a virtual call may reach.
class KeptInputs {
public:
  using Flows = std::function<const MirCarrierFlow &(const MirBody &)>;
  // Inputs of a call that are not arguments.
  static constexpr std::size_t receiver = static_cast<std::size_t>(-1);
  static constexpr std::size_t closure = static_cast<std::size_t>(-2);

  KeptInputs(const MirProgram &program, MirCarrierAnalysis &analysis,
             Flows flows)
      : program(program), analysis(analysis), flows(std::move(flows)) {}

  // The inputs of a call that may lead to the storage in question, one bit
  // each. The last argument bit stands for every argument past it.
  using Routes = std::uint64_t;
  static constexpr Routes everywhere = ~Routes{0};
  [[nodiscard]] static Routes route(std::size_t input);

  // Whether the callee of a call or construction may keep `input` in storage
  // that one of `routes` leads to. A callee that is not known may keep
  // anything.
  [[nodiscard]] bool calleeKeeps(const MirInstruction &call, std::size_t input,
                                 Routes routes);
  // `direct` leaves out what the function passes on only to its own locals.
  [[nodiscard]] bool functionKeeps(HirFunctionInstanceId function,
                                   std::size_t input, Routes routes,
                                   bool direct = false);
  // The answer for a body of this program, for its record.
  [[nodiscard]] bool keepsInput(MirBodyKind kind, std::size_t callee,
                                std::size_t input, bool lent, bool direct,
                                Routes routes);
  // What destroying an implementation of `view` does to its owner's callers,
  // as the record of a destructor says it.
  [[nodiscard]] std::string cleanupRecord(HirClassInstanceId view);
  // `packageRetention`, and whether the stores it names are all there are.
  // Without that, a caller takes any of them for one that is not named. Nullopt
  // if a caller needs the body because there are others.
  [[nodiscard]] std::optional<std::string>
  packageRecord(const MirFunctionInstance &function,
                const MirRetainingStoreEffects &effects);
  // Whether `function` or what it calls puts text or a reference in storage
  // whose layout does not show it (`ownedTextWriters`), for its record.
  [[nodiscard]] bool writesOwnedText(HirFunctionInstanceId function);
  // The inputs of `call` that may lead to storage of `body`: those that name
  // it, and those that something in the body connected to it.
  [[nodiscard]] Routes routesTo(const MirBody &body, const MirInstruction &call,
                                const std::vector<MirCarrierRoot> &storage);
  // The other locals and inputs of `body` that something in it connected to
  // `operand`, such as one whose address the operand's object holds.
  [[nodiscard]] std::vector<MirCarrierRoot>
  connectedTo(const MirBody &body, const MirOperand &operand);
  // Whether text can point into storage that a value of this type owns.
  [[nodiscard]] bool lendsText(const SemanticType &type);

private:
  struct How {
    // The input is a reference, and a view of what it refers to counts as
    // well as what that holds.
    bool lent = false;
    // A callee given no place but the caller's own locals is taken to keep
    // the input there. That misses a local passed on afterwards. It is used
    // for a method's receiver, whose contents every method can reach.
    bool direct = false;
    Routes routes = everywhere;
    auto operator<=>(const How &) const = default;
  };
  struct Query {
    MirBodyKind kind = MirBodyKind::Function;
    std::size_t callee = 0;
    std::size_t input = 0;
    How how;
    // Every override that a virtual call of `callee` may reach.
    bool dispatched = false;
    auto operator<=>(const Query &) const = default;
  };
  // Answers grow from "not kept". A query that found another one unkept is
  // asked again when that changes, until none does.
  struct Answer {
    bool kept = false;
    bool settled = false;
    std::set<Query> users;
  };
  // Body storage and values, joined where a pointer or reference may pass
  // from one to another.
  struct Links {
    using Node = std::pair<MirPlaceRootKind, std::size_t>;
    std::map<Node, Node> parents;
    Node find(Node node);
    void join(Node a, Node b) { parents[find(a)] = find(b); }
  };
  struct Callee {
    const MirBody *body = nullptr;
    const std::vector<SemanticType> *types = nullptr;
    const std::vector<HirBindingId> *bindings = nullptr;
  };
  // What the record of an omitted body answers, if it does.
  std::optional<bool> recorded(const Query &query, const std::string &record);
  bool recordedLambda(const Query &query, const std::string &record);
  // The answer known without the body, or nullopt with `callee` set.
  std::optional<bool> resolve(const Query &query, Callee &callee);
  bool ask(const Query &query);
  // The answer so far.
  bool keeps(const Query &query);
  bool evaluate(const Query &query);
  bool callKeeps(const MirInstruction &call, std::size_t input, How how);
  bool cleanupKeeps(const MirBody &body, const MirInstruction &instruction,
                    How how);
  bool cleanupKeeps(const std::optional<MirCleanup> &cleanup, How how);
  // Whether a value of this type may lead to storage that can hold text.
  bool leads(const SemanticType &type);
  struct TypeHash {
    std::size_t operator()(const SemanticType &type) const;
  };
  Links &links(const MirBody &body);
  const std::vector<const MirFunctionInstance *> &
  overrides(const MirFunctionInstance &method);

  const MirProgram &program;
  MirCarrierAnalysis &analysis;
  Flows flows;
  std::unordered_map<SemanticType, bool, TypeHash> leading;
  std::map<Query, Answer> answers;
  std::vector<Query> pending;
  std::vector<Query> solving;
  const Query *current = nullptr;
  std::optional<std::set<HirFunctionInstanceId>> ownedText;
  std::map<const MirBody *, Links> connected;
  // Of omitted bodies. Null if the record has none.
  std::map<std::pair<MirBodyKind, std::size_t>,
           std::shared_ptr<const BodyAnswers>>
      answered;
  std::map<HirFunctionInstanceId, std::vector<const MirFunctionInstance *>>
      dispatched;
};

// The instruction that defines a value.
[[nodiscard]] const MirInstruction *mirProducer(const MirBody &body,
                                                MirValueId id);
// The binding, receiver or program storage that an operand reads or borrows
// from. A capture is named by its symbol.
[[nodiscard]] std::optional<MirCarrierRoot>
mirOperandRoot(const MirBody &body, const MirOperand &operand);
// Whether caller storage whose contents are unknown may now hold a loan that
// `holds` accepts, or something unknown, because this body stored it there.
[[nodiscard]] bool mirStoredInto(const MirCarrierFlow &flow,
                                 const MirCarrierRoot &root,
                                 const std::function<bool(MirLoanId)> &holds);

} // namespace lang::mir_detail
