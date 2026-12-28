// #1511: A text is stored through a raw pointer field, and ends before the place it was stored in is read.
struct Raw<'a> { slot: *mut &'a str }
impl<'a> Raw<'a> {
    fn new(s: &mut &'a str) -> Self { Raw { slot: s } }
    fn put(&self, t: &'a str) { unsafe { *self.slot = t; } }
}
fn store<'s>(raw: &Raw<'s>, t: &'s str) { raw.put(t); }
fn main() {
    let mut out = "none";
    {
        let raw = Raw::new(&mut out);
        let text = String::from("a text that is long enough to be on the heap");
        store(&raw, &text);
    }
    std::process::exit(if out == "a text that is long enough to be on the heap" { 0 } else { 1 });
}
