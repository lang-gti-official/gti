A borrow last used in the left operand of `||` or `&&`, or in the condition of
`?:`, now ends before the other operands run. Code such as
`if (second != "key!" || cache.misses() != 2)`, where `second` borrows from
`cache`, was rejected with GTI-S2017 although the borrow was already over.
