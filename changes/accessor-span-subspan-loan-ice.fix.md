A subview of a temporary view whose source is a reference returned by a
method, such as `holder.items().as_span().subspan(1, 2)`, no longer fails with
an internal compiler error ("derived loan must be produced through its
declared parent loan"). The subview borrows the accessor's referent and can
outlive the temporary view, and writes to the owner while it is live are still
rejected.
