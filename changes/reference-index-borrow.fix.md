Forming a reference to an array element through another reference with a
run-time index, as in `mut S& s = t; mut int& z = s.v[k];`, no longer stops
the compiler with an internal error. An out-of-range index fails at run time
with `index_out_of_bounds`, as it does without the reference.
