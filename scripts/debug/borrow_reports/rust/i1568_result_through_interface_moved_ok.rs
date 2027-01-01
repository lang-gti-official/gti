trait First { fn first(&self) -> &i32; }
struct Numbers<'a> { at: &'a i32, own: Vec<i32> }
impl<'a> First for Numbers<'a> { fn first(&self) -> &i32 { &self.own[0] } }
impl<'a> Numbers<'a> { fn drop_all(&mut self) { self.own = Vec::new(); } }
fn ask<'k>(x: &'k (dyn First + 'k)) -> &'k i32 { x.first() }
fn main() {
    let n = 5;
    let mut numbers = Numbers { at: &n, own: vec![1] };
    let kept = ask(&numbers);
    let seen = *kept;
    let gone = numbers;
    std::process::exit(seen + *gone.first() - 2);
}
