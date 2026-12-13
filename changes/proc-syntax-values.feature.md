Procedural macros can use records containing syntax handles and pass constexpr
generator objects to constrained generic helpers. Records keep the same
compile-time lifetime as their syntax and cannot escape into runtime code.
