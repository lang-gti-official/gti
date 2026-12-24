Switch patterns can bind disjoint enum payload fields by reference in either
order, including multiple mutable fields. The compiler prepares their field
addresses before publishing sibling loans, while retaining checks against
overlapping access, owner replacement, and escaping references.
