#![allow(dead_code, unused_mut)]
struct Guard<'a> { value: &'a String }
impl Drop for Guard<'_> { fn drop(&mut self) { let _n = self.value.len(); } }
trait Bin { fn flush(&mut self) -> i32; }
struct Sink<'a, 'b> { out: &'b mut Vec<Guard<'a>>, s: &'a String }
impl Bin for Sink<'_, '_> { fn flush(&mut self) -> i32 { self.out.push(Guard { value: self.s }); 0 } }
trait Poller { fn poll(&mut self, b: &mut dyn Bin) -> i32; }
struct Plainly;
impl Poller for Plainly { fn poll(&mut self, b: &mut dyn Bin) -> i32 { b.flush() } }
fn relay(p: &mut dyn Poller, b: &mut dyn Bin) -> i32 { p.poll(b) }
fn main() {
    let mut xs = vec![String::from("a heap allocated element")];
    let mut out: Vec<Guard> = vec![];
    {
        let mut b = Sink { out: &mut out, s: &xs[0] };
        let mut p = Plainly; relay(&mut p, &mut b);
    }
    xs.clear();
}
