A mutable range loop can keep views of its elements, as in
`for (mut Box& box : boxes) { views.push_back(box.text()); }`. The views still
block changing the same element in that step, and changing the range after the
loop. A user-defined cursor opts in with the new `[[unsafe_disjoint]]`
attribute, which promises that it never yields overlapping elements.
