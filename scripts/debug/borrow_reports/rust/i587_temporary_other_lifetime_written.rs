struct Two<'o> { x: &'o i32, y: &'o i32 }
impl<'o> Two<'o> {
    fn new(x: &'o i32, y: &'o i32) -> Self { Two { x, y } }
    fn pick(self, first: bool) -> &'o i32 { if first { self.x } else { self.y } }
}
fn launder<'a, 'b>(keep: &'a i32, other: &'b i32) -> &'a i32 {
    let two: Two<'a> = Two::new(keep, other);
    two.pick(false)
}
fn main() { let b = 9; let c = 0; let r = launder(&b, &c); std::process::exit(*r); }
