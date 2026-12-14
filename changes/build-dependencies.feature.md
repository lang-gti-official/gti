A GTI build program can import packages listed in a new `[build-dependencies]`
manifest table, which takes the same registry, path and Git forms as
`[dependencies]`. A library can ship its code-generation step as a package, so
a consuming project's `build.gti` shrinks to a call into it instead of a copy.
Build dependencies are locked and fetched with the rest of the graph, are
visible only to the build program (also in the editor), and must for now be
plain GTI packages; `gti publish` does not yet accept them.
