struct View<'a> { value: &'a i32 }
struct Owner { items: Vec<i32> }
impl Owner {
    fn new(n: i32) -> Self { Owner { items: vec![n] } }
    fn view(&self) -> View<'_> { View { value: &self.items[0] } }
}
fn read(c: bool, n: &i32) -> i32 {
    let mut kept = View { value: n };
    let _ = kept.value;
    let owner = if c { Owner::new(4) } else { Owner::new(5) };
    kept = owner.view();
    *kept.value
}
fn main() {
    let n = 1;
    std::process::exit(if read(true, &n) == 4 { 0 } else { 1 });
}
