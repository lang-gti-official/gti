#[derive(Clone, Copy)]
struct V<'a> {
    n: &'a i32,
}
trait Call {
    type Out;
}
impl<T> Call for fn() -> T {
    type Out = T;
}
fn keep<'a>(_to: &mut V<'a>, _from: <fn() -> V<'a> as Call>::Out) {}
fn main() {
    let x = 0;
    let mut held = V { n: &x };
    {
        let y = 1;
        keep(&mut held, V { n: &y });
    }
    std::process::exit(*held.n);
}
