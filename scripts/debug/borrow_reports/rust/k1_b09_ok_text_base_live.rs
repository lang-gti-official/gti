fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
struct Named<'a> { text: &'a str }
struct Text<'a> { base: Named<'a> }
impl<'a> Text<'a> { fn new(text: &'a str) -> Self { Text { base: Named { text } } } }
fn main() {
    let s = long_text(); let t = Text::new(&s);
    std::process::exit(t.base.text.len() as i32 - 36);
}
