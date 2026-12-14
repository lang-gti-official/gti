Generic callbacks passed inline to a consuming method can now infer their
parameter types when the receiver is explicitly moved, including fields
and `std::move(this)`.
