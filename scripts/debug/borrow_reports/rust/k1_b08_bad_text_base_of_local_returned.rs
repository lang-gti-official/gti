fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
struct Named<'a> { text: &'a str }
struct Text<'a> { base: Named<'a> }
impl<'a> Text<'a> { fn new(text: &'a str) -> Self { Text { base: Named { text } } } }
fn make<'a>(anchor: &'a str) -> Text<'a> { let local = long_text(); Text::new(&local) }
fn main() {
    let s = String::from("x"); let t = make(&s);
    std::process::exit(t.base.text.len() as i32 - 36);
}
