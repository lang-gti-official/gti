Native code generation no longer searches a type for a mutex again at every use
of it, which took most of the build time of large packages.
