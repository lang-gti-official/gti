Borrowed text that a function stores through a raw pointer is rejected
(GTI-S2017) where it was missed: when the function came from a package's
compiled copy, so that `gti build` accepted what `gti check` rejects, and when
the text was stored inside a whole object.
