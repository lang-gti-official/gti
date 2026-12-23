- Run checked procedural macros and their helpers as native code in a separate
  worker process with `GTI_MACRO_ENGINE=aot`. The earlier in-process engine and
  its `GTI_NATIVE_MACROS` setting are gone, and setting it is an error.
