Add `[[unsafe_drop_unobserved]]` for a class whose destructor reads no borrowed
value it holds, such as a container that only destroys its elements. Its
values may then be destroyed after the text they view has ended. Standard
library containers, `std::shared_ptr`, `std::weak_ptr` and `std::ref_cell`
declare it.
