Reject sending a recursive type to another thread when its cycle denies it, such as a `[[no_share]]` type that holds a `std::weak_ptr` to itself. It was accepted.
