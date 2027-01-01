Add internal lifetime-opening constraint and independent verification kernels
for the RFC 0021 restoration work. Read protection, same-opening write provenance
and loop re-entry have separate checks. Production restoration remains conservative
until complete MIR inventories and result contracts are connected.

Preserve per-occurrence omitted/promised lifetime provenance through semantic
schemes, without changing lifetime equations or borrow acceptance. Unmapped
specializations and computed types retain unknown provenance.

Carry result occurrence provenance into concrete signatures and saved relation
identities, invalidating earlier rows without altering ordinary lifetime flows.

Retain explicit source-use type occurrences independently of lifetime-equation
pruning, preserving incomplete-use refusals and concrete slot checks.

Check whole-type lifetime bounds written inside bodies as mandatory obligations,
including nested suppliers and exported static caller requirements. Unknown or
incomplete supplier descriptions and missing source operations remain unproved.
