#pragma once

// Turns one MIR body into the plain borrow-check problem (RFC 0021 LC-3).
//
// Every flow of a value becomes subset constraints between the slots of its
// source and destination, stated by one exhaustive switch over instruction
// kinds. Conclusions of the older borrow analysis that MIR also carries (loan
// dependencies, return borrow origins, declared stores, EndBorrow) are not
// read. Anything the switch cannot state is reported as unsupported.

#include "types.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace lang::regions {

// The slots of one use of a declaration's signature.
struct Signature {
  std::optional<Typed> receiver;
  std::vector<Typed> parameters;
  std::optional<Typed> result;
  // The signature's lifetimes in a fixed order: the scheme's own, then the
  // slots of each type argument. Inferred relations name them by position.
  std::vector<Region> positions;
  // LC-7: nothing written names the lifetime.
  std::vector<bool> unwritten;
  std::vector<std::pair<Region, Region>> declared;
};

using InferredRelations = std::vector<std::pair<std::size_t, std::size_t>>;

// Inferred relations per declaration instance, by body address.
using InferredTable = std::map<std::pair<MirBodyKind, std::size_t>,
                               InferredRelations>;

struct FlowOrigin {
  MirInstructionId instruction = 0;
  std::string_view what;
};

struct GeneratedBody {
  Problem problem;
  // Parallel to the problem's flows, loans and accesses.
  std::vector<FlowOrigin> flows;
  std::vector<MirInstructionId> loans;
  std::vector<FlowOrigin> accesses;
  std::map<std::string, std::size_t> unsupported;
  Signature signature;
  // Position of each caller lifetime that has one.
  std::map<Region, std::size_t> positionOf;
  // Bodies whose inferred relations this one read.
  std::vector<std::pair<MirBodyKind, std::size_t>> callees;
};

[[nodiscard]] GeneratedBody generateBody(const HirProgram &hir,
                                         const MirProgram &program,
                                         TypeTable &types,
                                         MirBodyAddress address,
                                         const InferredTable &inferred);

} // namespace lang::regions
