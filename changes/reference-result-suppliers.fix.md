An override whose reference result may borrow a parameter that its base's
contract does not name is now rejected (GTI-S2042); calls through the base did
not keep that argument borrowed. A requirement naming one borrowed argument no
longer accepts a function whose result may also borrow another. Calling a stored
function item whose result may borrow several arguments, and relaying a
receiver-owned result through a generic callable, no longer cause internal
compiler errors.
