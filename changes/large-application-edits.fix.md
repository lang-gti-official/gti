Editing a function of a large application compiles only the changed functions
again. Programs with many functions, an embedded file or compiled
dependencies were compiled whole after every edit, because the record of the
last build was missing or could not cover them. When a program is too large to
record, `--verbose` now says so.
