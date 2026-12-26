unsafe fn put<'a>(to: &mut &'a str, item: *const &'a str) { unsafe { *to = *item; } }
fn main() { let s = String::from("a string on the heap that is long enough"); let mut out = "n"; let _ = out.len(); let v: &str = &s; unsafe { put(&mut out, &v); } std::process::exit(if out.starts_with('a') { 0 } else { 1 }); }
