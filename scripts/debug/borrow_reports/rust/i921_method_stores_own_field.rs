struct Point { y: i32 }
#[derive(Clone, Copy)]
struct Holder<'a> { p: &'a Point }
struct Cell { local: Point }
impl Cell { fn put<'a>(&'a self, h: &mut Holder<'a>) { *h = Holder { p: &self.local }; } }
fn main() {
    let mut owners = vec![];
    owners.push(Cell { local: Point { y: 0 } });
    let other = Point { y: 1 };
    let mut v = Holder { p: &other };
    owners[0].put(&mut v);
    for _ in 0..1000 { owners.push(Cell { local: Point { y: 7 } }); }
    std::process::exit(v.p.y);
}
