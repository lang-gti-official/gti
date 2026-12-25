#[derive(Clone, Copy)]
struct Ref<'a> { r: &'a i32 }
impl<'a> Ref<'a> { fn get(&self) -> i32 { *self.r } }
struct Box_<T> { item: T }
impl<T: Copy> Box_<T> {
    fn new(item: T) -> Self { Box_ { item } }
    fn set(&mut self, v: T) { self.item = v; }
    fn get(&self) -> T { self.item }
}
fn put<T: Copy>(l: &mut Box_<T>, v: T) { l.set(v); }
fn put_ref<'a>(l: &mut Box_<Ref<'a>>, v: Ref<'a>) { put(l, v); }
fn main() {
    let o = 0;
    let x = 7;
    let g: Box<dyn for<'a> Fn(&mut Box_<Ref<'a>>, Ref<'a>)> = Box::new(put_ref);
    let mut l = Box_::new(Ref { r: &o });
    g(&mut l, Ref { r: &x });
    std::process::exit(l.get().get() - 7);
}
