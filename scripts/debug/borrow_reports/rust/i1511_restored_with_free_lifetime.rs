// #1511: A restored object gets a lifetime that nothing ties to the one it was made with.
struct Writer<'a> { text: &'a str }
impl<'a> Writer<'a> {
    fn put(&mut self, next: &'a str) { self.text = next; }
    fn text_of(&self) -> &'a str { self.text }
}
fn restore<'e, 'a>(object: &'e mut ()) -> &'e mut Writer<'a> { unsafe { &mut *(object as *mut () as *mut Writer<'a>) } }
fn widen(text: &str) -> &'static str {
    let mut writer: Writer<'static> = Writer { text: "none" };
    let object = unsafe { &mut *(&mut writer as *mut Writer as *mut ()) };
    restore(object).put(text);
    restore(object).text_of()
}
fn main() {
    let call: fn(&str) -> &'static str = widen;
    let kept;
    { let text = String::from("a text that is long enough to be on the heap"); kept = call(&text); }
    std::process::exit(if kept == "a text that is long enough to be on the heap" { 0 } else { 1 });
}
