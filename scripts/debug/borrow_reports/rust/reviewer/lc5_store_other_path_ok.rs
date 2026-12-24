#![allow(dead_code)]
struct View<'a> { value: &'a i32 }
fn f<'a>(src: &'a mut Vec<i32>, out: &mut Vec<View<'a>>, k: bool) {
    if k { out.push(View { value: &src[0] }); return; }
    src.push(2);
}
fn main() {
    let mut src = vec![5];
    let mut out = Vec::new();
    f(&mut src, &mut out, true);
    std::process::exit(*out[0].value - 5);
}
