Indexing a field reached through a reference returned by a guard or carrier
accessor, such as `auto& frame = guard.get(); frame.rows[0]`, no longer fails
with an internal compiler error ("child loan is not contained within storage
protected by parent loan"). The element reborrows the accessor's result, so
moving the guard or changing the container while the element is live is still
rejected.
