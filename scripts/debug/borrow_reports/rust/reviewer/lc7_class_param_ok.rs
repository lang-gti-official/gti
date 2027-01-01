#[derive(Clone, Copy)]
struct Ref<'a> { r: &'a i32 }
impl<'a> Ref<'a> { fn get(&self) -> i32 { *self.r } }
fn good<'a>(list: &mut Vec<Ref<'a>>, x: &'a i32) { list.push(Ref { r: x }); }
fn main() {
    let x = 1;
    let mut l = vec![];
    good(&mut l, &x);
    std::process::exit(l[0].get() - 1);
}
