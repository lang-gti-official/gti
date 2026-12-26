use std::sync::atomic::{AtomicI64, Ordering};
static DROPPED: AtomicI64 = AtomicI64::new(0);
struct Entry<'a> { text: &'a str }
impl Drop for Entry<'_> { fn drop(&mut self) { DROPPED.fetch_add(1, Ordering::Relaxed); } }
struct Holder<'a> { data: Vec<Entry<'a>> }
impl<'a> Holder<'a> {
    fn replace(&mut self, next: Vec<Entry<'a>>) -> Vec<Entry<'a>> { std::mem::replace(&mut self.data, next) }
    fn exchange(&mut self, other: &mut Holder<'a>) {
        let previous = std::mem::take(&mut self.data);
        self.data = other.replace(previous);
    }
}
fn main() {
    let mut keep = Holder { data: vec![] };
    {
        let owner = String::from("text");
        let mut scratch = Holder { data: vec![] };
        scratch.data.push(Entry { text: "literal" });
        scratch.data[0].text = &owner;
        keep.exchange(&mut scratch);
    }
    let same = keep.data[0].text == "text";
    std::process::exit(if same { 0 } else { 1 });
}
