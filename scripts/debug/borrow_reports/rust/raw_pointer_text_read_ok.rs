unsafe fn at<'a>(item: *const &'a str) -> &'a str { unsafe { *item } }
fn main() {
  let s = String::from("a string on the heap that is long enough"); let v: &str = &s;
  let out = unsafe { *(&v as *const &str) };
  std::process::exit(if out.starts_with('a') { 0 } else { 1 });
}
