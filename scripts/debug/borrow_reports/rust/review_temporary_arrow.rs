struct View<'a> { value: &'a i32 }
impl View<'_> { fn get(&self) -> i32 { *self.value } }
struct Plain { n: i32 }
impl Plain { fn look(&self) -> View<'_> { View { value: &self.n } } }
struct Peek<'a> { owner: &'a Plain }
impl Drop for Peek<'_> { fn drop(&mut self) {} }
impl std::ops::Deref for Peek<'_> { type Target = Plain; fn deref(&self) -> &Plain { self.owner } }
fn main() {
    let plain = Plain { n: 3 };
    let held = Peek { owner: &plain }.look();
    std::process::exit(held.get() - 3);
}
