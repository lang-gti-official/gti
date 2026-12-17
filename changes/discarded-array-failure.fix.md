Fix an internal compiler error when a program discards the result of a call that
can fail and returns a fixed array of class objects, such as
`[[discard]] make_pair(divisor)` where `make_pair` returns `Point[2]`.
