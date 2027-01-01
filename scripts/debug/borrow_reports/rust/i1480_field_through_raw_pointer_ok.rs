#[derive(Clone, Copy)]
struct V<'a> { n: &'a i32 }
unsafe fn read(p: *const V) -> i32 { unsafe { *(*p).n } }
fn main() { let k = 0; let v = V { n: &k }; std::process::exit(unsafe { read(&v) }); }
