#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
struct Base<'a> { item: View<'a> }
impl<'a> Base<'a> { fn new(item: View<'a>) -> Self { Base { item } } }
struct Under<'a> { base: Base<'a> }
impl<'a> Under<'a> { fn new(x: &'a i32) -> Self { Under { base: Base::new(View { value: x }) } } }
fn main() {
    let mut o = 1;
    let d = Under::new(&o);
    let seen = *d.base.item.value;
    o = 2;
    std::process::exit(seen - 1);
}
