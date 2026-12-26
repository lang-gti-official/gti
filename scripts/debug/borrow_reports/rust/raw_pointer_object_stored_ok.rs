#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
unsafe fn put<'a>(to: &mut View<'a>, item: *const View<'a>) { unsafe { *to = *item; } }
fn main() { let first = 1; let own = 2; let mut out = View { value: &first }; let _ = out.value; let v = View { value: &own }; unsafe { put(&mut out, &v); } std::process::exit(*out.value - 2); }
