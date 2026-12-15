Speed up incremental builds that rerun procedural macros from dependencies
and imported project modules. Verified programs can now handle changed
arguments, nested calls, configuration flags and repeated analysis passes.
Macros that previously competed for one cache file can now coexist
within the same disk space limit. Repeated source paths in saved expansions
also take less space, leaving room for more calls in large projects.
