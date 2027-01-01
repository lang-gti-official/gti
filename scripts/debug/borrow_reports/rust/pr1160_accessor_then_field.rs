struct Holder { items: Vec<i32> }
struct View<'a> { holder: &'a mut Holder }
impl<'a> View<'a> { fn get(&mut self) -> &mut Holder { self.holder } }
fn main() {
    let mut holder = Holder { items: vec![0] };
    let mut view = View { holder: &mut holder };
    let h = view.get();
    let first = &h.items[0];
    view.holder.items.push(2);
    std::process::exit(*first);
}
