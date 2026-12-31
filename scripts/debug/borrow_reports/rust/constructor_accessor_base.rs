struct Shelf { value: i32 }
impl Shelf {
    fn get(&self) -> &i32 { &self.value }
    fn read(&self) -> i32 { self.value }
}
struct Base { e: i32 }
impl Base { fn new(e: &i32, n: i32) -> Self { Base { e: e + n } } }
struct Derived { base: Base }
impl Derived { fn new(shelf: &mut Shelf) -> Self { Derived { base: Base::new(shelf.get(), shelf.read()) } } }
fn main() {
    let mut shelf = Shelf { value: 3 };
    let base = Derived::new(&mut shelf);
    std::process::exit(base.base.e - 6);
}
