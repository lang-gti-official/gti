`gti format [path...]` formats `.gti` files from the command line with the
editor's formatter and each file's nearest `.gti-format`, rewriting changed
files atomically; with no path it formats the current directory, skipping
hidden and `build` directories. `gti format --check` writes nothing, lists the
files that would change and exits 1 if any would; a missing path or failed
write exits 74 and a source the formatter rejects (such as invalid UTF-8)
exits 65.
