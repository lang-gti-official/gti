// #1511: The text outlives the place it is stored in.
struct Raw<'a> { slot: *mut &'a str }
impl<'a> Raw<'a> {
    fn new(s: &mut &'a str) -> Self { Raw { slot: s } }
    fn put(&self, t: &'a str) { unsafe { *self.slot = t; } }
}
fn store<'s>(raw: &Raw<'s>, t: &'s str) { raw.put(t); }
fn main() {
    let text = String::from("a text that is long enough to be on the heap");
    let mut out = "none";
    {
        let raw = Raw::new(&mut out);
        store(&raw, &text);
    }
    std::process::exit(if out == "a text that is long enough to be on the heap" { 0 } else { 1 });
}
