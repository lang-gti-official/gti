Borrowing from a field reached through a reference returned by a guard or
carrier accessor, such as `auto& frame = guard.get();` followed by
`frame.rows[0]` or `frame.title.view()`, no longer fails with an internal
compiler error ("child loan is not contained within storage protected by
parent loan"). The element or view reborrows the accessor's result, so moving
the guard or changing the field while it is live is still rejected.
