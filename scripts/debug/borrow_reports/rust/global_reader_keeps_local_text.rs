struct Reporter<'a> { seen: &'a str }
impl<'a> Reporter<'a> { fn set(&mut self, next: &'a str) { self.seen = next; } }
impl Drop for Reporter<'_> { fn drop(&mut self) { println!("{}", self.seen); } }
static REPORTER: std::sync::Mutex<Reporter<'static>> = std::sync::Mutex::new(Reporter { seen: "" });
fn main() {
    let text = String::from("a text that is long enough for the heap");
    REPORTER.lock().unwrap().set(&text);
}
