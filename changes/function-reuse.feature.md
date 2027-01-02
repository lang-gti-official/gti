An edited `-O0` build now redoes only the functions that the edit affects:
those whose own code changed, and those that rely on something that did, such
as a type, a constant or what a callee can do. Generic instances, methods,
constructors, destructors and lambdas are reused like other functions, a
comment redoes nothing, and several edits in a row need no complete build
between them. `--verbose` says how many functions were redone and how many of
those needlessly, and `GTI_REDONE_FUNCTIONS=<file>` lists each one with its
reason. Dependencies that are folders on this machine
are part of this: an edit in one redoes only what it affects. Most errors in an
edited function are shown after checking that function alone.
