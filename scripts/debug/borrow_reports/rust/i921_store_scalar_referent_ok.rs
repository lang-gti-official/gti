struct Holder<'a> { p: &'a i32 }
fn put<'a>(h: &mut Holder<'a>, s: &'a i32) { *h = Holder { p: s }; }
fn main() {
    let owner = 0;
    let other = 1;
    let mut v = Holder { p: &other };
    put(&mut v, &owner);
    std::process::exit(*v.p);
}
