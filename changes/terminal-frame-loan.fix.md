Borrowing from a field reached through a reference returned by a guard or
carrier accessor, such as `auto& frame = guard.get();` followed by
`frame.rows[0]` or `frame.title.view()`, or directly from the temporary in
`guard.get().title.view()`, no longer fails with an internal compiler error
("child loan is not contained within storage protected by parent loan"). The
element or view reborrows the accessor's result, so moving the guard or
changing the field while it is live is still rejected.

A view taken through a guard accessor and stored in a variable that outlives
the guard's block, as in `text = guard.get().view();` inside an inner block,
is now rejected with GTI-S2017 when the guard is dropped, instead of failing
with an internal compiler error ("loan is ended before its child reborrow").
Binding such a span or view in the guard's own scope, and failure cleanup
after it, compile as expected.
