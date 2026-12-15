Accept views stored into a local through a mutable reference to it, including
a base-class reference, once the reference is no longer used. The local now
holds what was stored, and the reference's own borrow ends at its last use.
