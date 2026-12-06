A lambda that captures by reference a local view of a `std::string`, a local
class holding a reference, or another lambda that borrows, as in
`[&view]() { return view.size(); }`, no longer causes an internal compiler
error. The closure keeps the captured value's owners borrowed until its last
use.
