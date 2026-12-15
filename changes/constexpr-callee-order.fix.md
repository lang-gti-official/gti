A constexpr standard-library function that a compile-time evaluation reaches
only on some paths, such as a `std::array` iterator's `operator->`, is
available whichever `static_assert` or constant runs first. Previously a later
evaluation that reached it could fail with GTI-S2057 ("The constexpr definition
of ... must be available before this constant-evaluated call") after an
earlier evaluation of the same function had taken another path.
