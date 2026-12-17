Compound assignment, `++` and `--` on a field of a fixed-array element
(`items[i].count += n`, `o.rows[i].cells[j].v++`) now read the field before
evaluating the right operand, as for any other place. `a[0].n += a[0].n += 3`
gave the wrong result, and `++`/`--` on such a field failed to compile.

A compound assignment, `++` or `--` on an element of a fixed array, or on a
field of one, no longer fails with an internal compiler error (GTI-B0001)
when another element or field of the same array has been moved out
(`take(std::move(rs[0])); rs[1].v[k] += 8;`). Updating or reading the moved
element is still rejected.
