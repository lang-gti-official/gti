struct Quiet<'a> { owner: &'a mut i32 }
fn f<'a>(s: &'a mut i32, t: &'a mut i32) -> &'a mut i32 { let v = Quiet { owner: s }; &mut *v.owner }
fn main() {
    let mut x = 1; let mut y = 2; let r = f(&mut x, &mut y); *r = 5;
    std::process::exit(0);
}
