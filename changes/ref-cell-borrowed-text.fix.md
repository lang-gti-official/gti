A `std::ref_cell` can no longer be given borrowed text or objects that hold
references (`GTI-S2045`), which let safe code read freed memory. Store a copy,
such as a `std::string`. Text that lives for the whole program is still allowed.
