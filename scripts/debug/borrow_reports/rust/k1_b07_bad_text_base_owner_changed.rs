fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn other_text() -> String { String::from("another text, which is longer than the first one was, so new storage") }
struct Named<'a> { text: &'a str }
struct Text<'a> { base: Named<'a> }
impl<'a> Text<'a> { fn new(text: &'a str) -> Self { Text { base: Named { text } } } }
fn main() {
    let mut s = long_text(); let t = Text::new(&s); s = other_text();
    std::process::exit(t.base.text.len() as i32 - 36);
}
