#![allow(dead_code, unused_mut)]
struct Guard<'a> { value: &'a String }
impl Drop for Guard<'_> { fn drop(&mut self) { let _n = self.value.len(); } }
trait Bin { fn flush(&mut self) -> i32; }
struct Sink<'a, 'b> { out: &'b mut Vec<Guard<'a>>, s: &'a String }
impl Bin for Sink<'_, '_> { fn flush(&mut self) -> i32 { self.out.push(Guard { value: self.s }); 0 } }
struct Base;
impl Base { fn new(y: &mut dyn Bin) -> Self { y.flush(); Base } }
struct Derived { base: Base }
impl Derived { fn new(y: &mut dyn Bin) -> Self { Derived { base: Base::new(y) } } }
fn main() {
    let mut xs = vec![String::from("a heap allocated element")];
    let mut out: Vec<Guard> = vec![];
    {
        let mut b = Sink { out: &mut out, s: &xs[0] };
        let _f = Derived::new(&mut b);
    }
    xs.clear();
}
