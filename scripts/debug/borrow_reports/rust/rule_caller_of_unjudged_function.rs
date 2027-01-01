#[derive(Clone, Copy)]
struct V<'a> {
    n: &'a i32,
}
fn put<'a>(to: &mut V<'a>, from: V<'a>) {
    let add = |n: i32| *from.n + n;
    if add(1) > 0 {
        *to = from;
    }
}
fn main() {
    let x = 0;
    let mut held = V { n: &x };
    {
        let y = 0;
        put(&mut held, V { n: &y });
    }
    std::process::exit(*held.n);
}
