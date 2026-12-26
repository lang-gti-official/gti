// #1511: The same object, restored from an erased reference: its lifetime has to be the one it was erased with.
struct Raw<'a> { slot: *mut &'a str }
impl<'a> Raw<'a> {
    fn new(s: &mut &'a str) -> Self { Raw { slot: s } }
    fn put(&self, t: &'a str) { unsafe { *self.slot = t; } }
}
struct Any<'s> { object: &'s () }
impl<'s> Any<'s> {
    fn new<T>(target: &'s T) -> Self { Any { object: unsafe { &*(target as *const T as *const ()) } } }
    fn cast<T>(&self) -> &'s T { unsafe { &*(self.object as *const () as *const T) } }
}
fn main() {
    let mut out = "none";
    {
        let raw = Raw::new(&mut out);
        let text = String::from("a text that is long enough to be on the heap");
        Any::new(&raw).cast::<Raw>().put(&text);
    }
    std::process::exit(if out == "a text that is long enough to be on the heap" { 0 } else { 1 });
}
