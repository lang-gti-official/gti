use std::marker::PhantomData;
struct Named<'a> { text: &'a str }
struct T2<'a, 'b> { base: Named<'a>, b: PhantomData<&'b str> }
impl<'a, 'b> T2<'a, 'b> { fn new(x: &'a str, y: &'b str) -> Self { T2 { base: Named { text: y }, b: PhantomData } } }
fn main() {
    let s = String::from("ab"); let u = String::from("cd"); let t = T2::new(&s, &u);
    std::process::exit(t.base.text.len() as i32 - 2);
}
