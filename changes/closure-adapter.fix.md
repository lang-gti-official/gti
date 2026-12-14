A lambda created in a selected generic `if constexpr` branch can now be
passed to another generic function or stored in `std::move_only_function`
without triggering “Unknown lambda value”. Its invocation and borrowing
restrictions still apply.
