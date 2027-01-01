struct Box_ { value: i32 }
struct Base<'r> { stored: &'r Box_ }
struct Derived<'a, 'b> { base: Base<'b>, own: &'a Box_ }
impl<'a, 'b> Derived<'a, 'b> { fn get(self) -> &'b i32 { &self.base.stored.value } }
fn main() {
    let x = Box_ { value: 1 };
    let y = Box_ { value: 0 };
    let r = Derived { base: Base { stored: &y }, own: &x }.get();
    std::process::exit(*r);
}
