Incremental development builds can recheck a changed integer or Boolean
function in isolation when its inputs are local and its effects stay the
same. Changes to runtime return literals can also reuse verified code
and rebuild only the affected LLVM units.
