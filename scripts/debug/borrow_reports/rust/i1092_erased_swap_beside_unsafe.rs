extern "C" { fn free(p: *mut std::ffi::c_void); }
fn main() {
    let mut exchange: Box<dyn for<'a> FnMut(&mut Vec<&'a str>, &mut Vec<&'a str>)> =
        Box::new(|a, b| { std::mem::swap(a, b); unsafe { free(std::ptr::null_mut()) }; });
    let mut out: Vec<&str> = vec![];
    {
        let owner = String::from("text");
        let mut inner: Vec<&str> = vec![];
        inner.push(&owner);
        exchange(&mut out, &mut inner);
    }
    std::process::exit(if out[0] == "text" { 0 } else { 1 });
}
