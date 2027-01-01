Building with debug information (`-g`) no longer stops with an internal compiler error when a variable is initialized or assigned from a narrower integer, as in `int64_t total = count;`.
