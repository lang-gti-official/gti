#[derive(Clone, Copy)]
struct V<'a> {
    n: &'a i32,
}
trait Get<'a> {
    fn get(&self) -> V<'a>;
}
struct Own<'a> {
    n: &'a i32,
}
impl<'a> Get<'a> for Own<'a> {
    fn get(&self) -> V<'a> {
        V { n: self.n }
    }
}
fn main() {
    let x = 0;
    let own = Own { n: &x };
    let got: V = own.get();
    std::process::exit(*got.n + x);
}
