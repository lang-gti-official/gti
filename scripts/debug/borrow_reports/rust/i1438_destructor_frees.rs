struct Box { values: Vec<i32> }
struct Holder<'o> { direct: &'o mut Box }
struct Loud<'o> { base: Holder<'o> }
impl Drop for Loud<'_> { fn drop(&mut self) { self.base.direct.values = vec![]; } }
impl<'o> Loud<'o> { fn consumed(self) -> &'o i32 { &self.base.direct.values[0] } }
fn main() {
    let mut b = Box { values: vec![3] };
    let r = Loud { base: Holder { direct: &mut b } }.consumed();
    std::process::exit(*r - 3);
}
