A view or text returned from an object's own storage now keeps the object
borrowed, also when the object stores a reference. `View get(Ref& ref)` that
returns a view of `ref.own` let the caller change, move or end `ref` while the
view was in use. This is now rejected with GTI-S2017, for functions,
closures and methods that return text, also when the result is an enum. The
object stays borrowed when such a view is passed on through further calls or
stored in another view.

A view that is still used after its object's scope ended is reported with
GTI-S2017 at that use, instead of an internal compiler error.
