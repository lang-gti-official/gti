// #1514: The pointer says that the text is static.
struct Writer<'a> { text: &'a str }
impl<'a> Writer<'a> {
    fn put(&mut self, next: &'a str) { self.text = next; }
    fn text_of(&self) -> &'a str { self.text }
}
fn widen(text: &'static str) -> &'static str {
    let mut writer: Writer<'static> = Writer { text: "none" };
    writer.put(text);
    writer.text_of()
}
fn main() {
    let call: fn(&'static str) -> &'static str = widen;
    let kept;
    kept = call("a text that is long enough to be on the heap");
    std::process::exit(if kept == "a text that is long enough to be on the heap" { 0 } else { 1 });
}
