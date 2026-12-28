struct View<'a> { value: &'a i32 }
struct Base { n: i32 }
impl Base { fn new(_seen: View, target: &mut i32) -> Self { *target = 5; Base { n: 1 } } }
struct Own { base: Base }
impl Own { fn new(y: &i32, x: &mut i32) -> Self { Own { base: Base::new(View { value: y }, x) } } }
fn main() { let z = 1; let mut o = 1; let d = Own::new(&z, &mut o); std::process::exit(d.base.n - 1); }
