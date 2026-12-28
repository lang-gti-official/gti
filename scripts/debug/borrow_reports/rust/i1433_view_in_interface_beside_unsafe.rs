unsafe extern "C" { fn free(p: *mut std::ffi::c_void); }
struct View<'a> { text: &'a str }
impl<'a> View<'a> { fn new(text: &'a str) -> Self { unsafe { free(std::ptr::null_mut()) }; View { text } } }
trait Look { fn same(&self) -> bool; }
struct Plain<'a> { seen: View<'a> }
impl Look for Plain<'_> { fn same(&self) -> bool { self.seen.text == "a heap allocated owner of the text" } }
fn main() {
    let mut out = Vec::<Box<dyn Look + '_>>::new();
    {
        let owner = String::from("a heap allocated owner of the text");
        out.push(Box::new(Plain { seen: View::new(&owner) }));
    }
    let same = out[0].same();
    drop(out);
    std::process::exit(if same { 0 } else { 1 });
}
