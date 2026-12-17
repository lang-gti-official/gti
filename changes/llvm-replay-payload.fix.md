Fix an LLVM compiler crash when a consuming switch moves a by-value enum
parameter containing an owned callback. Vectors can store and consume
these enum values while preserving their cleanup.
