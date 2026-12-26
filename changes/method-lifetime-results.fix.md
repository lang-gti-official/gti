A method or interface method whose result names a lifetime of its own, such as
`int&<a> pick<lifetime a>(int&<a> x, int& y)`, may be called through a
reference parameter and its result returned or stored. The result borrows the
argument for `x`. It was refused with GTI-S2127 as a borrow of the object.
