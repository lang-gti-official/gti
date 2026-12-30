#pragma once

#include "gti/mir_verifier.h"

namespace lang::mir_detail {

// What a loan notes of its source and its producer has to agree with the
// instructions and the signature of its body.
//
// The native judgment follows instructions and does not read these notes, but
// code generation takes addresses from them: which parameter a loan of the
// caller stands for, which place a borrow of a carrier selects, and which
// instruction fills a loan's slot. A wrong note would generate code for another
// program than the judged one. The earlier checker finds it on its way through
// the loan flow; this check needs no flow.
[[nodiscard]] MirVerificationResult
verifyMirLoanRecords(const MirProgram &program, const MirBody &body,
                     std::size_t owner);

// The place that a borrow designates when its operand names only the loan of a
// carrier, such as a reference that an iterator returned: the address is not
// the carrier's, so code generation takes it from the source of the new loan.
[[nodiscard]] const MirPlace *referentBehindCarrier(const MirBody &body,
                                                    const MirOperand &operand,
                                                    const MirLoan &produced);

} // namespace lang::mir_detail
