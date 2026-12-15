#pragma once
#include "gti/mir.h"
#include <memory>

namespace lang {
class VerifiedMacroUnit;

// Compiler-private scalar entry, independent of the selected application ABI.
// All words are host uint64_t. No pointers or compiler-owned objects cross it.
namespace macro_abi {
inline constexpr std::uint64_t version = 1;
inline constexpr std::uint64_t syntaxVersion = 2;
inline constexpr unsigned maxFrames = 64;
enum Word : unsigned {
  Version,
  Input,
  StepLimit,
  DepthLimit,
  Steps,
  Depth,
  Result,
  Failure,
  Owner,
  Block,
  Instruction,
  Site,
  Detail,
  Trace,
  Words = Trace + 3 * maxFrames
};
// A syntax entry extends the scalar packet. The function address is
// supplied only by the worker, never serialized or controlled by GTI.
enum SyntaxWord : unsigned {
  RequestIdentity = Words,
  Generation,
  Callback,
  Invocations,
  ServiceSite,
  First,
  Second,
  Third,
  Answer,
  // Text addresses and lengths are private to the worker process. Only
  // references to derived values are returned to the compiler.
  TextSize,
  SyntaxWords
};
using Service = std::uint32_t (*)(std::uint64_t *, std::uint64_t) noexcept;
enum Limit : std::uint64_t {
  ArgumentBudget = 1,
  DispatchBudget,
  DepthBudget,
  ReceiverBudget,
  ValueBudget,
  FieldBudget
};
enum Status : std::uint32_t { Invalid, Success, Failed };
using Entry = std::uint32_t (*)(std::uint64_t *, std::uint64_t);
} // namespace macro_abi

class ProceduralLowering final {
public:
  // Admission owns its proof. As with VerifiedLoweredProgram, copies cannot
  // leave an empty moved-from seal.
  ProceduralLowering(std::shared_ptr<const VerifiedMacroUnit>,
                     HirFunctionInstanceId);
  static ProceduralLowering macro(std::shared_ptr<const VerifiedMacroUnit>);
  struct ServiceSite {
    MirInstructionId id;
    IntrinsicKind kind;
    unsigned arity;
    HirFunctionInstanceId owner;
    MirBlockId block;
    MirInstructionId instruction;
    bool operator==(const ServiceSite &) const = default;
  };
  std::span<const ServiceSite> services() const { return services_; }
  const ServiceSite &serviceSite(HirFunctionInstanceId, MirInstructionId) const;
  const auto &literals() const { return literals_; }
  bool isMacro() const { return macro_; }
  bool isHandle(const SemanticType &) const;
  // Private packet IDs share a namespace across callable body kinds.
  uint32_t frame(MirBodyAddress) const;
  MirBodyAddress address(uint64_t frame) const;
  struct Work {
    size_t units = 0, bulk = 0;
  };
  size_t valueWork(const SemanticType &) const;
  Work work(MirBodyAddress, const MirInstruction *) const;

  const VerifiedMacroUnit &unit() const { return *unit_; }
  ProceduralLowering(const ProceduralLowering &) = default;
  ProceduralLowering &operator=(const ProceduralLowering &) = delete;
  const MirProgram &mir() const;
  const TargetInfo &host() const;
  HirFunctionInstanceId root() const { return root_; }
  std::span<const MirBodyAddress> bodies() const { return bodies_; }
  std::string symbol() const;

private:
  ProceduralLowering(std::shared_ptr<const VerifiedMacroUnit>,
                     HirFunctionInstanceId, bool);
  bool macro_;
  std::vector<ServiceSite> services_;
  std::vector<std::string> literals_;
  std::shared_ptr<const VerifiedMacroUnit> unit_;
  HirFunctionInstanceId root_;
  std::vector<MirBodyAddress> bodies_;
};

[[nodiscard]] ConstantEvaluationFailure proceduralFailure(DefinedFailureCode);

class ProceduralObject final {
public:
  static ProceduralObject emit(const ProceduralLowering &,
                               std::string *ir = nullptr);
  const ProceduralLowering &plan() const { return plan_; }
  const std::string &bytes() const { return bytes_; }

private:
  ProceduralObject(const ProceduralLowering &plan, std::string bytes)
      : plan_(plan), bytes_(std::move(bytes)) {}
  ProceduralLowering plan_;
  std::string bytes_;
};
} // namespace lang
