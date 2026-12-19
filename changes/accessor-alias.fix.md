A reference returned by a carrier's accessor, such as `mut auto& h =
view.get();` on a `View` that stores `mut Holder& h`, now keeps the stored
referent borrowed against access through the carrier's own reference field.
Programs that wrote `view.h.items.push_back(...)`, or read `view.h`, while
`h` or an element reference taken from it was still live were accepted and
could leave that reference dangling after a reallocation. They are now
rejected with GTI-S2017. A read-only accessor result still allows reads
through the field.
