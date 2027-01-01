struct Box_ { value: i32 }
struct Pair<'a, 'b> { first: &'a Box_, second: &'b Box_ }
struct Holder<'a, 'b> { pair: Pair<'a, 'b> }
impl<'a, 'b> Holder<'a, 'b> { fn get(self) -> &'b i32 { &self.pair.second.value } }
fn main() {
    let x = Box_ { value: 1 };
    let y = Box_ { value: 0 };
    let r = Holder { pair: Pair { first: &x, second: &y } }.get();
    std::process::exit(*r);
}
