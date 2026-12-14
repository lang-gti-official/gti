Avoid repeated compiler passes when an edit affects a chain of callers
whose checks cannot be reused. Direct calls to another function with the
same name no longer force unrelated callers to rebuild when their binding
is known.
