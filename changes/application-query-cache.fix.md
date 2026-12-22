Incremental development builds now reuse checked functions when a system
library requires relinking. Edits recheck callers whose dependencies changed,
including indirect callbacks, persistent storage accesses and macro file reads.
