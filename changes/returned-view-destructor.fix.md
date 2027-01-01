Returning a view made through a `mut` reference that a by-value parameter or a
local object holds is now rejected (GTI-S2017) if that object's destructor can
still write through the reference as the function returns. Previously
`return View<_>(growing.values[0u64]);` was accepted, and the returned view could
read freed storage.
