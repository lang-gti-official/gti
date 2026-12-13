GTI now accepts static spans selected by a helper and embedded bytes stored
through a wrapper in a caller-owned vector. The borrow checker still rejects
storing a view of a local vector in caller-owned storage.
