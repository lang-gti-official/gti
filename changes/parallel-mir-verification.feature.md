Large project builds now check independent MIR bodies in parallel under
the existing `--jobs` budget. Workers share completed call-effect analysis
while retaining the same borrow, lifetime and cleanup checks.
