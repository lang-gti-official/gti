The `unused-unsafe` warning (`GTI-S2100`) no longer appears on an `unsafe` block
that calls a C function without pointers. The block promises that the C code runs
no callback it kept that changes what is borrowed there, so removing `unsafe`
would remove that promise.
