#![allow(dead_code, unused_mut)]
struct Guard<'a> { value: &'a String }
impl Drop for Guard<'_> { fn drop(&mut self) { let _n = self.value.len(); } }
trait Bin { fn flush(&mut self) -> i32; }
struct Sink<'a, 'b> { out: &'b mut Vec<Guard<'a>>, s: &'a String }
impl Bin for Sink<'_, '_> { fn flush(&mut self) -> i32 { self.out.push(Guard { value: self.s }); 0 } }
struct Point { x: i32, y: i32 }
trait Pump { fn give(&mut self, b: &mut dyn Bin) -> Point; }
struct Plain;
impl Pump for Plain { fn give(&mut self, b: &mut dyn Bin) -> Point { Point { x: b.flush(), y: 0 } } }
fn main() {
    let mut xs = vec![String::from("a heap allocated element")];
    let mut out: Vec<Guard> = vec![];
    {
        let mut b = Sink { out: &mut out, s: &xs[0] };
        let mut p = Plain; let pump: &mut dyn Pump = &mut p; let _d = pump.give(&mut b);
    }
    xs.clear();
}
