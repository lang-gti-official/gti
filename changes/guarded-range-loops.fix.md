Fixed an internal compiler error when a callback iterates over a vector
through a captured `ref_cell` guard and returns early from the loop.
