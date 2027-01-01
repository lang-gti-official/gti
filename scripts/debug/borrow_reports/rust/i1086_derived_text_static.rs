use std::sync::Mutex;
static SAVED: Mutex<&'static str> = Mutex::new("");
struct Named<'a> { text: &'a str }
impl<'a> Named<'a> { fn label(&self) -> &'a str { self.text } }
fn remember(shape: &Named) { *SAVED.lock().unwrap() = if shape.label().is_empty() { "" } else { "text" }; }
fn build() {
    let owner = String::from("text");
    let named = Named { text: &owner };
    remember(&named);
}
fn main() {
    build();
    std::process::exit(if *SAVED.lock().unwrap() == "text" { 0 } else { 1 });
}
