Accept a function that returns a `mut` reference parameter whose lifetime is
known to outlive the result's only through a parameter such as
`View<b>&<a> hint`. A reference to an object that borrows for `b` can live no
longer than `b`, so the parameter says that `b` outlives `a`. Such a program
ended in an internal compiler error. The argument stays borrowed while the
result is in use.
