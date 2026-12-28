// #1511: The restored type has no lifetime parameter, so no lifetime is chosen for it.
struct Writer { text: &'static str }
impl Writer {
    fn put(&mut self, next: &'static str) { self.text = next; }
    fn text_of(&self) -> &'static str { self.text }
}
fn restore<'e>(object: &'e mut ()) -> &'e mut Writer { unsafe { &mut *(object as *mut () as *mut Writer) } }
fn widen(text: &'static str) -> &'static str {
    let mut writer: Writer = Writer { text: "none" };
    let object = unsafe { &mut *(&mut writer as *mut Writer as *mut ()) };
    restore(object).put(text);
    restore(object).text_of()
}
fn main() {
    let kept;
    kept = widen("a text that is long enough to be on the heap");
    std::process::exit(if kept == "a text that is long enough to be on the heap" { 0 } else { 1 });
}
