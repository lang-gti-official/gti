Temporary borrow guards now support chained `at()` reads and mutable element
access through `operator*`, including element assignment. Derived references
and views retain their guard until the full expression ends and cannot escape
that boundary. Guard cleanup also runs when an accessor or later operand fails.
