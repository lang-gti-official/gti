Formatting keeps the space after `and` and `or` before a parenthesis
(`a or (b and c)` no longer becomes `a or(b and c)`); keeps `Window& window`
reference markers in lambda and requires-expression parameters typed by
another file instead of writing `Window & window`; writes compound
requirements as `{ value.size() } -> int;` on one line and keeps a trailing
`requires requires(...) { ... }` clause's body brace on the clause; and no
longer expands a brace initializer on a second pass after
`BreakMethodChains: OnePerLine` or `OnePerLineIncludingFirst` breaks a method
chain inside it.
