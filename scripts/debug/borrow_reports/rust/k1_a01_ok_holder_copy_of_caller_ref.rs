struct Holder<'a> { owner: &'a i32 }
impl Drop for Holder<'_> { fn drop(&mut self) {} }
fn f<'a>(x: &'a i32) -> &'a i32 { let h = Holder { owner: x }; h.owner }
fn main() {
    let n = 3; let r = f(&n);
    std::process::exit(*r - 3);
}
