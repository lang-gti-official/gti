- Procedural macros now run as native code in a separate worker process by
  default on macOS and Linux. `GTI_MACRO_ENGINE=interpreter` selects the
  interpreter. A macro the native engine cannot run is an error that says so.
  Nothing falls back silently. The earlier in-process engine and
  its `GTI_NATIVE_MACROS` setting are gone, and setting it is an error.
- `gti_lsp` runs procedural macros natively too. A macro it cannot run is a
  diagnostic, and a newer edit stops the macros of the older text. It saves
  compiled macros only while no open file has unsaved changes.
