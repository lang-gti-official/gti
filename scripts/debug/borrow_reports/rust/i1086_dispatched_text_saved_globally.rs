use std::sync::Mutex;
static SAVED: Mutex<&'static str> = Mutex::new("");
trait Shape<'a> { fn label(&self) -> &'a str { "" } }
struct Named<'a> { text: &'a str }
impl<'a> Shape<'a> for Named<'a> { fn label(&self) -> &'a str { self.text } }
fn remember<'a>(shape: &dyn Shape<'a>) { *SAVED.lock().unwrap() = shape.label(); }
fn build() {
    let owner = String::from("text");
    let named = Named { text: &owner };
    remember(&named);
}
fn main() {
    build();
    std::process::exit(if *SAVED.lock().unwrap() == "text" { 0 } else { 1 });
}
