Add opt-in native borrow-checker qualification with `GTI_NATIVE_BORROW_CHECK=1`.
Safe caller-store programs require a complete fresh native proof through
optimizer replay and backend admission, with separate cache policy identities.
The compiler's default checking policy is unchanged.
Direct local conflicts require a complete native judgment, and erased-reference
reads retain their checked owner and access dependencies. Unsupported restoration
still refuses proof.
