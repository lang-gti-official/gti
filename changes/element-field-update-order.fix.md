Compound assignment, `++` and `--` on a field of a fixed-array element
(`items[i].count += n`, `o.rows[i].cells[j].v++`) now read the field before
evaluating the right operand, as for any other place. `a[0].n += a[0].n += 3`
gave the wrong result, and `++`/`--` on such a field failed to compile.
