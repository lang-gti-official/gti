#pragma once

#include "gti/diagnostic.h"
#include "gti/region_scheme.h"

#include <string>
#include <utility>
#include <vector>

namespace lang {

class HirProgram;
struct RegionCheckReport;
class MirProgram;
class SemanticVisitor;
class SourceManager;
class StagedMirProgram;
struct StagedRegionCheckTestAccess;

// The lifetime check (RFC 0021) of one staged program, before it runs. Only
// semantic analysis can ask for it, because only that has the signatures, and
// only `StagedMirProgram` can do it, for the MIR that it has just lowered. So a
// program that needs this check and was not accepted never reaches a caller.
class StagedRegionCheck final {
public:
  StagedRegionCheck(const StagedRegionCheck &) = delete;
  StagedRegionCheck &operator=(const StagedRegionCheck &) = delete;
  // Why the program was refused. Empty before the check and after a success.
  [[nodiscard]] const std::vector<Diagnostic> &errors() const {
    return errors_;
  }
  // Whether all that is wrong is that the value of the constant's own
  // expression borrows from something that ends.
  [[nodiscard]] bool resultEscapes() const { return resultEscapes_; }

private:
  friend class SemanticVisitor;
  friend class StagedMirProgram;
  friend struct StagedRegionCheckTestAccess;
  StagedRegionCheck(RegionSchemeProvider &schemes, const SourceManager &sources,
                    std::string compilation, std::size_t expression = 0)
      : schemes(schemes), sources(sources), compilation(std::move(compilation)),
        expression(expression) {}
  [[nodiscard]] bool accepts(const HirProgram &hir, MirProgram &mir);
  // Decides by the verdicts and by the bodies that the program has, not by
  // whether there is a message. `messages` only say why.
  [[nodiscard]] bool decide(const RegionCheckReport &report,
                            std::vector<Diagnostic> messages,
                            const HirProgram &hir, const MirProgram &mir);

  RegionSchemeProvider &schemes;
  const SourceManager &sources;
  std::string compilation;
  // The declaration that stands for the constant's expression, if any.
  std::size_t expression;
  std::vector<Diagnostic> errors_;
  bool resultEscapes_ = false;
};

} // namespace lang
