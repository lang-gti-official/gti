// #1514: The function needs a static text, and its conversion to a function pointer does not say so.
struct Writer<'a> { text: &'a str }
impl<'a> Writer<'a> {
    fn put(&mut self, next: &'a str) { self.text = next; }
    fn text_of(&self) -> &'a str { self.text }
}
fn widen(text: &str) -> &'static str {
    let mut writer: Writer<'static> = Writer { text: "none" };
    writer.put(text);
    writer.text_of()
}
fn main() {
    let call: fn(&str) -> &'static str = widen;
    let kept;
    { let text = String::from("a text that is long enough to be on the heap"); kept = call(&text); }
    std::process::exit(if kept == "a text that is long enough to be on the heap" { 0 } else { 1 });
}
