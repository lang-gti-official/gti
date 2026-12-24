#![allow(dead_code)]
struct View<'a> { value: &'a i32 }
fn f<'a>(src: &'a mut Vec<i32>, out: &mut Vec<View<'a>>, k: bool) {
    if k { out.push(View { value: &src[0] }); return; }
    src.push(2);
}
fn main() {}
