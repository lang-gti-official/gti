struct Box { value: i32 }
struct Loud<'o> { direct: &'o mut Box }
impl Drop for Loud<'_> { fn drop(&mut self) { self.direct.value = 99; } }
impl<'o> Loud<'o> { fn consumed(self) -> &'o i32 { &self.direct.value } }
fn main() {
    let mut b = Box { value: 3 };
    let r = Loud { direct: &mut b }.consumed();
    std::process::exit(*r - 3);
}
