#![allow(dead_code, unused_mut)]
struct Guard<'a> { value: &'a String }
impl Drop for Guard<'_> { fn drop(&mut self) { let _n = self.value.len(); } }
trait Bin { fn flush(&mut self) -> i32; }
struct Sink<'a, 'b> { out: &'b mut Vec<Guard<'a>>, s: &'a String }
impl Bin for Sink<'_, '_> { fn flush(&mut self) -> i32 { self.out.push(Guard { value: self.s }); 0 } }
struct Inner<'a> { y: &'a mut dyn Bin }
impl Inner<'_> { fn fl(&mut self) -> i32 { self.y.flush() } }
struct Through<'a> { i: Inner<'a> }
impl<'a> Through<'a> { fn new(y: &'a mut dyn Bin) -> Self { let mut t = Through { i: Inner { y } }; t.i.fl(); t } }
fn main() {
    let mut xs = vec![String::from("a heap allocated element")];
    let mut out: Vec<Guard> = vec![];
    {
        let mut b = Sink { out: &mut out, s: &xs[0] };
        let _t = Through::new(&mut b);
    }
    xs.clear();
}
