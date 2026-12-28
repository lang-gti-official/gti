Restore the elided-result signature in the #927 historical comparison and retain the formerly mislabeled explicit-result program as an accepted GTI/Rust control. The checker policy is unchanged.
Strict historical qualification now rejects incomplete reports and unrelated primary diagnostics, and compares resolved primary locations during replay.

Strict historical qualification preserves compiler crashes, internal errors and resource-limit failures before auditing report completeness or diagnostic placement.
