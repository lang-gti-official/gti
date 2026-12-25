Editing a function of a large application more often compiles only the changed
functions again. Programs with many functions, an embedded file or compiled
dependencies were always compiled whole after an edit, because the record of
the last build was missing or could not cover them. Some edits still compile
everything; `--verbose` names the reason, also when a program is too large to
record.
