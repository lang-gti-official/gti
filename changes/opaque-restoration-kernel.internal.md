Add internal lifetime-opening constraint and independent verification kernels
for the RFC 0021 restoration work. Read protection, same-opening write provenance
and loop re-entry have separate checks. Production restoration remains conservative
until complete MIR inventories and result contracts are connected.
