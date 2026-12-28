unsafe extern "C" { fn free(p: *mut std::ffi::c_void); }
struct View<'a> { text: &'a str }
impl<'a> View<'a> { fn new(text: &'a str) -> Self { unsafe { free(std::ptr::null_mut()) }; View { text } } }
fn main() {
    let owner = String::from("a heap allocated owner of the text");
    let mut out = Vec::new();
    let mut push = || {
        out.push(View::new(&owner));
    };
    push();
    std::process::exit(if out[0].text == "a heap allocated owner of the text" { 0 } else { 1 });
}
