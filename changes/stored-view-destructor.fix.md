Storing a view made through a `mut` reference that a by-value parameter or a
local object holds into storage the caller owns, as in
`out.push_back(View<_>(growing.values[0u64]));`, is now rejected (GTI-S2017) if
that object's destructor can still write through the reference as the function
returns. Previously it was accepted, and the caller could read freed storage.
