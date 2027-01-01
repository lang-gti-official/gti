#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn f<'a>(src: &'a mut Vec<i32>, out: &mut Vec<View<'a>>) {
    let mut i = 0;
    while i < 2 {
        out.push(View { value: &src[0] });
        i += 1;
    }
}
fn main() {
    let mut src = vec![5];
    let mut out = Vec::new();
    f(&mut src, &mut out);
    std::process::exit(out[0].get() - 5);
}
