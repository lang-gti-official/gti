#[derive(Clone, Copy)]
struct View<'a> { value: &'a str }
struct Base<'a> { item: View<'a> }
impl<'a> Base<'a> { fn new(item: View<'a>) -> Self { Base { item } } }
struct Under<'a> { base: Base<'a> }
impl<'a> Under<'a> { fn new(x: &'a String) -> Self { Under { base: Base::new(View { value: x.as_str() }) } } }
fn main() {
    let mut o = String::from("a text long enough for the heap, yes");
    let d = Under::new(&o);
    let same = d.base.item.value.len() == 36;
    o = String::from("zzzz");
    std::process::exit(if same { 0 } else { 1 });
}
