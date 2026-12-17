A compound assignment operator defined by a class, called on an array element
selected with a run-time index (`items[k] += 4`), now checks the index first and
fails with `index_out_of_bounds` when it is out of range. It used to write
outside the array.
