A method that stores a text parameter through a reference member of its
receiver, such as `this.holder.text = text`, no longer causes an internal
compiler error. The parameter now requires ownerless text: a literal-backed
view is accepted and a view of a local owner is rejected with GTI-S2045 at the
call.
