extern "C" { fn free(p: *mut std::ffi::c_void); }
struct Named<'a> { text: &'a str }
impl<'a> Named<'a> {
    fn new(text: &'a str) -> Self {
        unsafe { free(std::ptr::null_mut()) };
        Named { text }
    }
    fn label(&self) -> &'a str { self.text }
}
fn main() {
    let owner = String::from("text");
    let named = Named::new(&owner);
    std::process::exit(if named.label() == "text" { 0 } else { 1 });
}
