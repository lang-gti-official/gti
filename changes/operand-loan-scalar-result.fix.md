Accept a later operand of `&&`, `||`, `?:` or another binary operator that
uses an owner borrowed by an earlier operand, when that operand completes to a
built-in scalar and the temporary holding the borrow runs no cleanup code, as
in `lock.get().text.view() == "d" && lock.get().items.size() == 1`. A
temporary with a destructor or lock-guard cleanup, a closure, or a borrow
stored or returned by the operand still keeps the owner borrowed until the end
of the full expression, so such programs remain rejected with GTI-S2017. Any
temporary left by the operand whose cleanup runs code and whose type could hold
a borrow, such as a `std::vector` of guards built from a reference argument,
also keeps every loan of that operand, so
`make_guards(o.get().n).size() == 1 && o.set(4) == 4` stays rejected while
`std::vector<int>` results do not.
