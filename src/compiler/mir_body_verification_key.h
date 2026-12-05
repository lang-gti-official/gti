#pragma once

#include "gti/mir.h"

namespace lang::mir_detail {
std::string functionBodyVerificationKey(const MirBody &body,
                                        const MirProgram *program);
bool copiedReferenceCallResult(const MirInstruction &producer,
                               const MirProgram *program);
} // namespace lang::mir_detail
