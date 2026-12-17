`++` and `--` on a fixed-array element selected at a run-time index, such as
`values[k]++` or `--grid[0][k]`, did not check the index: with an index out of
range they read and changed memory outside the array without an error. This
affects every release up to and including 0.494.0. `values[k] += 1`, other
compound assignments, plain reads and writes, and vector elements were always
checked. The update now stops with runtime error GTI-R0007
(`index_out_of_bounds`) before it reads or writes the element.
