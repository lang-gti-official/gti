struct Two<'o> { x: &'o i32, y: &'o i32 }
impl<'o> Two<'o> {
    fn new(x: &'o i32, y: &'o i32) -> Self { Two { x, y } }
    fn pick(self, first: bool) -> &'o i32 { if first { self.x } else { self.y } }
}
fn launder<'a>(keep: &'a i32, value: i32) -> &'a i32 {
    let result = Two::new(keep, &value).pick(false);
    result
}
fn main() { let b = 9; let c = 0; let r = launder(&b, c); std::process::exit(*r); }
