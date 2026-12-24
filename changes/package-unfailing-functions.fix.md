Projects with dependencies build faster: a function that cannot fail is compiled
from source instead of being called through a package's compiled copy. Such a
copy could make the borrow check reject the program and restart the build with
every package compiled from source.
