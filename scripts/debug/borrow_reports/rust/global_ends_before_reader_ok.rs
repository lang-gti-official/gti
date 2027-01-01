struct Reporter<'a> { seen: &'a str }
impl<'a> Reporter<'a> { fn set(&mut self, next: &'a str) { self.seen = next; } }
impl Drop for Reporter<'_> { fn drop(&mut self) { println!("{}", self.seen); } }
static TEXT: std::sync::LazyLock<String> = std::sync::LazyLock::new(|| String::from("a text that is long enough for the heap"));
static REPORTER: std::sync::LazyLock<Reporter<'static>> = std::sync::LazyLock::new(|| Reporter { seen: TEXT.as_str() });
fn main() {
    println!("{}", REPORTER.seen.len());
}
