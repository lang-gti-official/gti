extern "C" { fn free(p: *mut std::ffi::c_void); }
fn main() {
    let calls: Vec<Box<dyn for<'a> Fn(&mut Vec<&'a str>, &mut Vec<&'a str>) -> i32>> = vec![Box::new(|a, b| { std::mem::swap(a, b); unsafe { free(std::ptr::null_mut()) }; 1 })];
    let mut out: Vec<&str> = vec![];
    {
        let owner = String::from("text");
        let mut from: Vec<&str> = vec![];
        from.push(&owner);
        calls[0](&mut out, &mut from);
    }
    std::process::exit(if out[0] == "text" { 0 } else { 1 });
}
