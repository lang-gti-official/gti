use std::sync::Mutex;
extern "C" { fn free(p: *mut std::ffi::c_void); }
static SAVED: Mutex<&'static str> = Mutex::new("");
struct Named<'a> { text: &'a str }
impl<'a> Named<'a> {
    fn new(text: &'a str) -> Self {
        unsafe { free(std::ptr::null_mut()) };
        Named { text }
    }
    fn label(&self) -> &'a str { self.text }
}
fn build() {
    let owner = String::from("text");
    let named = Named::new(&owner);
    *SAVED.lock().unwrap() = named.label();
}
fn main() {
    build();
    std::process::exit(if *SAVED.lock().unwrap() == "text" { 0 } else { 1 });
}
