struct Point { y: i32 }
#[derive(Clone, Copy)]
struct Holder<'a> { p: &'a Point }
fn put<'a>(h: &mut Holder<'a>, s: &'a Point) {
    let mut t = vec![];
    t.push(Holder { p: s });
    *h = t[0];
}
fn main() {
    let mut owners = vec![];
    owners.push(Point { y: 0 });
    let other = Point { y: 1 };
    let mut v = Holder { p: &other };
    put(&mut v, &owners[0]);
    for _ in 0..1000 { owners.push(Point { y: 7 }); }
    std::process::exit(v.p.y);
}
