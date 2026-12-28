#[derive(Clone, Copy)]
struct V<'a> {
    n: &'a i32,
}
trait Shape {
    fn put(&mut self, _to: &mut V<'_>, _from: V<'_>) {}
}
struct Odd {
    seen: i32,
}
impl Shape for Odd {
    fn put(&mut self, to: &mut V<'_>, from: V<'_>) {
        let add = |n: i32| *from.n + n;
        if add(1) > self.seen {
            *to = from;
        }
    }
}
fn run(shape: &mut dyn Shape) -> i32 {
    let x = 0;
    let mut held = V { n: &x };
    {
        let y = 0;
        shape.put(&mut held, V { n: &y });
    }
    *held.n
}
fn main() {
    std::process::exit(run(&mut Odd { seen: 0 }));
}
