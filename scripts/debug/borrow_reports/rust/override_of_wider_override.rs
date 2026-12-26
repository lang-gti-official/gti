struct View<'a> { value: &'a i32 }
trait Sink<'a> { fn put(&mut self, x: &'a i32); fn first(&self) -> i32; }
trait Any<'a>: Sink<'a> { fn put_any(&mut self, x: &i32); }
struct Keeper<'a> { items: Vec<View<'a>> }
impl<'a> Sink<'a> for Keeper<'a> {
    fn put(&mut self, x: &'a i32) { self.put_any(x) }
    fn first(&self) -> i32 { if self.items.len() > 0 { *self.items[0].value } else { 5 } }
}
impl<'a> Any<'a> for Keeper<'a> { fn put_any(&mut self, x: &'a i32) { self.items.push(View { value: x }); } }
fn send<'a>(s: &mut dyn Any<'a>, x: &i32) { s.put_any(x) }
fn main() {
    let mut k = Keeper { items: Vec::new() };
    { let n = 5; send(&mut k, &n); }
    std::process::exit(k.first() - 5);
}
