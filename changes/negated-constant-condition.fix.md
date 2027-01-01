A branch on a negated constant, such as `if (!true)`, is followed like one on the
constant itself. A move in the branch that never runs no longer stops the build
with an internal compiler error (`GTI-B0001`).
