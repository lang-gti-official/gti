extern "C" { fn free(p: *mut std::ffi::c_void); }
struct Holder<'a> { value: &'a str }
impl<'a> Holder<'a> { fn put(&mut self, input: &'a str) { self.value = input; } }
fn main() {
    let store: for<'a> fn(&mut Holder<'a>, &'a str) = |target, input| {
        unsafe { free(std::ptr::null_mut()) };
        target.put(input);
    };
    let mut holder = Holder { value: "" };
    {
        let owner = String::from("text");
        store(&mut holder, &owner);
    }
    std::process::exit(if holder.value == "text" { 0 } else { 1 });
}
