Keep the selected field’s address and lifetime when returning a reference from an enum pattern. Reject returns that outlive the supplying field or enum borrow.

Accept constructor-built enum results whose field order swaps two reference suppliers, while checking each field against its exact owner.
