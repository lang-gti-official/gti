#![allow(dead_code)]
struct Box_ { value: i32 }
struct Pair<'a, 'b> { first: &'a Box_, second: &'b Box_ }
impl<'a, 'b> Pair<'a, 'b> { fn get(self) -> &'b i32 { &self.second.value } }
fn main() {
    let x = Box_ { value: 1 };
    let y = Box_ { value: 0 };
    let r = Pair { first: &x, second: &y }.get();
    std::process::exit(*r);
}
