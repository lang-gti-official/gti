struct Point { y: i32 }
#[derive(Clone, Copy)]
struct Holder<'a> { p: &'a Point }
struct Store { list: Vec<Point> }
impl Store { fn put<'a>(&'a self, h: &mut Holder<'a>) { *h = Holder { p: &self.list[0] }; } }
fn main() {
    let mut owners = Store { list: vec![] };
    owners.list.push(Point { y: 0 });
    let other = Point { y: 1 };
    let mut v = Holder { p: &other };
    owners.put(&mut v);
    for _ in 0..1000 { owners.list.push(Point { y: 7 }); }
    std::process::exit(v.p.y);
}
