A procedural macro can make new expressions in a constructor's initializer list
and inside a generic function or class. The compiler crashed there, for some
macros only with `-g` or in a project profile with debug information (#1428, #1548).
