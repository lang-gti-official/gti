Fix an internal compiler error when borrowing a conditional literal subview as
a read-only function argument. The compiler independently verifies that every
declared supplier holds no live or expired owner dependency.
