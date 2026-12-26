struct Note<'a> { text: &'a str }
unsafe fn at<'a>(item: *const Note<'a>) -> &'a str { unsafe { (*item).text } }
fn main() { let s = String::from("a string on the heap that is long enough"); let mut out = "n"; let _ = out.len(); let v = Note { text: &s }; unsafe { out = at(&v); } std::process::exit(if out.starts_with('a') { 0 } else { 1 }); }
