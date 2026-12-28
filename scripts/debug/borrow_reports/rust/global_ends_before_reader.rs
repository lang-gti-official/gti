struct Reporter<'a> { seen: &'a str }
impl<'a> Reporter<'a> { fn set(&mut self, next: &'a str) { self.seen = next; } }
impl Drop for Reporter<'_> { fn drop(&mut self) { println!("{}", self.seen); } }
fn main() {
    let mut reporter = Reporter { seen: "" };
    let text = String::from("a text that is long enough for the heap");
    reporter.set(&text);
}
