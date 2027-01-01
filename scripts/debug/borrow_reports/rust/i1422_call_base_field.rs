#![allow(dead_code, unused_mut)]
struct Guard<'a> { value: &'a String }
impl Drop for Guard<'_> { fn drop(&mut self) { let _n = self.value.len(); } }
trait Bin { fn flush(&mut self) -> i32; }
struct Sink<'a, 'b> { out: &'b mut Vec<Guard<'a>>, s: &'a String }
impl Bin for Sink<'_, '_> { fn flush(&mut self) -> i32 { self.out.push(Guard { value: self.s }); 0 } }
struct HasRef<'a> { y: &'a mut dyn Bin }
struct FromBase<'a> { base: HasRef<'a> }
impl<'a> FromBase<'a> { fn new(y: &'a mut dyn Bin) -> Self { let f = FromBase { base: HasRef { y } }; f.base.y.flush(); f } }
fn main() {
    let mut xs = vec![String::from("a heap allocated element")];
    let mut out: Vec<Guard> = vec![];
    {
        let mut b = Sink { out: &mut out, s: &xs[0] };
        let _f = FromBase::new(&mut b);
    }
    xs.clear();
}
