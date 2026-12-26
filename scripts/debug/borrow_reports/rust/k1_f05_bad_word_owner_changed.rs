fn yes() -> bool { true }
fn long_text() -> String { String::from("a text long enough for the heap, yes") }
fn other_text() -> String { String::from("another text, which is longer than the first one was, so new storage") }
struct Named<'a> { text: &'a str }
struct Text<'a> { base: Named<'a> }
impl<'a> Text<'a> { fn new(text: &'a str) -> Self { Text { base: Named { text } } } }
enum Word<'a> { Text(&'a str), Nothing }
fn size(w: Word) -> i32 { match w { Word::Text(t) => t.len() as i32, Word::Nothing => 0 } }
fn main() {
    let mut s = long_text(); let mut w = Word::Nothing; w = Word::Text(&s); s = other_text();
    std::process::exit(size(w) - 36);
}
