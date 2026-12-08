A lambda can change the values it owns and move them out. `[mut n]` and
`[mut p = std::move(p)]` let the body change a capture, and the change is kept
between calls. A lambda that moves a capture out can be called once, as
`std::move(f)()` or where it is written.
