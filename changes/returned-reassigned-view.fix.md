A function may now give a local view a new borrow and then return it, as in
`mut View<_> view = View<_>(first); view = View<_>(second); return view;`. This
also works when only some paths assign it, in a branch or a loop, and for
objects with several lifetimes such as `Pair<a, b>`. Such programs were rejected
with GTI-S2017 or stopped with an internal compiler error. Each part of the
result must still come from an owner that the result's lifetime names. Returning
a reassigned object after a call stored a borrow of the object's own field in it
is now rejected on every path. Previously it was accepted if the object was
reassigned in a branch, and the returned object could read freed storage.
