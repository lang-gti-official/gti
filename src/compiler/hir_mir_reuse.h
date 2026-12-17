#pragma once

#include "gti/hir.h"
#include "gti/mir.h"

#include <map>
#include <mutex>

namespace lang {
class MirVerificationCache;
struct FrontendWorkMetrics;

struct LoweredLeaf {
  HirBody hir;
  MirBody mir;
};

struct LoweringGeneration {
  std::string context;
  std::map<std::string, LoweredLeaf> leaves;
};

class LoweringStore {
  friend class LoweringReuse;
  std::mutex mutex;
  std::uint64_t ticket = 0;
  std::shared_ptr<const LoweringGeneration> current;
};

// A fresh request discovers instances and establishes parameter bindings.
// Only the read-only MIR lookup runs in parallel on the body workers.
class LoweringReuse {
public:
  LoweringReuse(MirVerificationCache &, std::string, FrontendWorkMetrics *);
  bool restoreHir(const HirFunctionInstance &, const SemanticModel &, HirBody &,
                  HirValueId, HirStatementId, PlaceDomain);
  bool restoreMir(const HirFunctionInstance &, const FailureMetadata &,
                  MirBody &) const;
  void publish(const HirProgram &, const MirProgram &);

private:
  struct Candidate {
    std::string key;
    const FunctionDecl *source;
    std::vector<const Expr *> expressions;
    const LoweredLeaf *hit = nullptr;
  };
  LoweringStore &store;
  std::uint64_t ticket;
  FrontendWorkMetrics *work;
  std::shared_ptr<const LoweringGeneration> previous;
  std::string context;
  std::map<HirFunctionInstanceId, Candidate> candidates;
};
} // namespace lang
