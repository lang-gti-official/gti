struct Holder<'a> { owner: &'a i32 }
impl Drop for Holder<'_> { fn drop(&mut self) {} }
struct C { n: i32 }
impl C { fn good(&self) -> &i32 { let h = Holder { owner: &self.n }; h.owner } }
fn main() {
    let c = C { n: 1 }; let r = c.good();
    std::process::exit(*r - 1);
}
