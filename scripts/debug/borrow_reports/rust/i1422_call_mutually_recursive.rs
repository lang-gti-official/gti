#![allow(dead_code, unused_mut)]
struct Guard<'a> { value: &'a String }
impl Drop for Guard<'_> { fn drop(&mut self) { let _n = self.value.len(); } }
trait Bin { fn flush(&mut self) -> i32; }
struct Sink<'a, 'b> { out: &'b mut Vec<Guard<'a>>, s: &'a String }
impl Bin for Sink<'_, '_> { fn flush(&mut self) -> i32 { self.out.push(Guard { value: self.s }); 0 } }
fn mutual(y: &mut dyn Bin, n: i32) -> i32 { if n == 0 { return y.flush(); } other(y, n - 1) }
fn other(y: &mut dyn Bin, n: i32) -> i32 { mutual(y, n) }
fn main() {
    let mut xs = vec![String::from("a heap allocated element")];
    let mut out: Vec<Guard> = vec![];
    {
        let mut b = Sink { out: &mut out, s: &xs[0] };
        mutual(&mut b, 2);
    }
    xs.clear();
}
