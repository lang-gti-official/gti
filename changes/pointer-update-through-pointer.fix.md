A raw pointer behind another raw pointer can be updated in place:
`(*q)++`, `q[0] += 1`, `*q -= 1` and `s->pointer++`. They stopped with an
internal compiler error (GTI-B0001) or as not implemented (GTI-B0003).
