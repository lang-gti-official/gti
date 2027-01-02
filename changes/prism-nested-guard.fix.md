Reading an owned value through nested temporary `std::ref_cell` guards
no longer triggers a spurious GTI-S2017 when the guarded object owns a
managed thread handle. References into the guarded object still cannot
outlive the guard.
