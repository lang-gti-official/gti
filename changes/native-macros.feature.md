Procedural macros (`#macro(proc)`) now compile to native code and run in a
separate process on macOS and Linux. The compiled code and the expansions are
reused between builds. A macro that the native engine cannot run is an error
that names it; `GTI_MACRO_ENGINE=interpreter` selects the previous engine. One
value in a macro may be up to 8 MiB. `GTI_NATIVE_MACROS` and
`GTI_NATIVE_MACRO_TRACE` are gone, and setting one is an error.
