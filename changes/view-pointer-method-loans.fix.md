Calling a view method such as `substr` on a text view reached through a smart
pointer (`h->v.substr(0, 3)`) or a raw pointer (`(*p).substr(1)`) no longer
stops the compiler with an internal error.
