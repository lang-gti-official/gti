Accept moving out of a nested fixed-array element (`grid[1][0]`) or a field of
an array element (`rows[1].name`) and then assigning it again or reading a
sibling, instead of failing with an internal compiler error (GTI-B0001).
Moving through a dynamic index anywhere on such a path is now the language
error GTI-S2018, and move diagnostics name the exact nested place.
