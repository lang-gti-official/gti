Local callbacks can now take ownership of a vector containing thread-confined
handles, including weak pointers to `std::ref_cell`, when passed through a
generic helper. Sending these handles to another thread remains an error.
