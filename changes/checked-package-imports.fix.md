Reuse verified library work when a project imports package modules directly
and their complete dependency graph still matches the compiled library.
Check eligible functions from these libraries on demand and preserve
the original visibility of constants in their local initializers.
