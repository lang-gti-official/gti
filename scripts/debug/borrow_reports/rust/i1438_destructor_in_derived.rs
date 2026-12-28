struct Box { value: i32 }
struct Holder<'o> { direct: &'o mut Box }
struct Loud<'o> { base: Holder<'o> }
impl Drop for Loud<'_> { fn drop(&mut self) { self.base.direct.value = 99; } }
impl<'o> Loud<'o> { fn consumed(self) -> &'o i32 { &self.base.direct.value } }
fn main() {
    let mut b = Box { value: 3 };
    let r = Loud { base: Holder { direct: &mut b } }.consumed();
    std::process::exit(*r - 3);
}
