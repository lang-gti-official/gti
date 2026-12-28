#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
unsafe fn at<'a>(item: *const View<'a>) -> View<'a> { unsafe { *item } }
fn main() { let first = 1; let own = 2; let mut out = View { value: &first }; let _ = out.value; let v = View { value: &own }; unsafe { out = at(&v); } std::process::exit(*out.value - 2); }
