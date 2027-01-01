A statement can use a view that a method of a temporary returns, such as
`Text().view().get()`, when the temporary has no destructor or comes from `?:`
(#1434). The compiler stopped with an internal error.
A view of a temporary from `?:`, or from `?` without a destructor, can no longer
be stored beyond its statement (#1526). It was accepted and read freed memory.
