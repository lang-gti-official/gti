struct View<'a> { value: &'a i32 }
trait Sink<'a> { fn put(&mut self, x: &'a i32); fn first(&self) -> i32; }
struct Keeper<'a> { items: Vec<View<'a>> }
impl<'a> Sink<'a> for Keeper<'a> {
    fn put(&mut self, x: &'a i32) { self.items.push(View { value: x }); }
    fn first(&self) -> i32 { *self.items[0].value }
}
fn send<'a>(s: &mut dyn Sink<'a>, x: &'a i32) { s.put(x); }
fn main() {
    let n = 4;
    let mut k = Keeper { items: Vec::new() };
    send(&mut k, &n);
    std::process::exit(k.first() - 4);
}
