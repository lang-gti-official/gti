Reduce compile times for programs that invoke long procedural macros, such as a Tailwind-style utility parser, by pruning dead values while borrow checking a body that is still being lowered.
