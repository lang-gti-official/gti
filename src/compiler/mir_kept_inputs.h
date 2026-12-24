#pragma once

#include "mir_carrier_flow.h"

#include <functional>
#include <map>
#include <set>
#include <tuple>

namespace lang::mir_detail {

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

  // For the callee of a call or construction. A callee that is not known may
  // keep anything.
  [[nodiscard]] bool calleeKeeps(const MirInstruction &call, std::size_t input);
  // `direct` leaves out what the function passes on only to its own locals.
  [[nodiscard]] bool functionKeeps(HirFunctionInstanceId function,
                                   std::size_t input, bool direct = false);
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
    auto operator<=>(const How &) const = default;
  };
  struct Query {
    MirBodyKind kind = MirBodyKind::Function;
    std::size_t callee = 0;
    std::size_t input = 0;
    How how;
    auto operator<=>(const Query &) const = default;
  };
  struct Callee {
    const MirBody *body = nullptr;
    const std::vector<SemanticType> *types = nullptr;
    const std::vector<HirBindingId> *bindings = nullptr;
  };
  // The answer known without the body, or nullopt with `callee` set.
  std::optional<bool> resolve(const Query &query, Callee &callee);
  bool ask(const Query &query);
  bool keeps(const Query &query, std::set<Query> &visited);
  bool callKeeps(const MirInstruction &call, std::size_t input, How how,
                 std::set<Query> &visited);
  bool cleanupKeeps(const MirBody &body, const MirInstruction &instruction,
                    How how, std::set<Query> &visited);
  const std::vector<const MirFunctionInstance *> &
  overrides(const MirFunctionInstance &method);

  const MirProgram &program;
  MirCarrierAnalysis &analysis;
  Flows flows;
  std::map<Query, bool> answers;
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
