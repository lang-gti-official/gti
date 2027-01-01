A call to a package's function that stores a temporary borrow or text, such as
`add_all(list, texts.as_span())`, is no longer rejected with GTI-S2017 when the
same program in one file compiles. The package now records that it names every
store of a function, and libraries compiled by earlier versions are rebuilt.
