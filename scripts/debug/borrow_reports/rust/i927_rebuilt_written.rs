struct Point { y: i32 }
#[derive(Clone, Copy)]
struct Holder<'a> { p: &'a Point }
fn get<'a>(s: &Holder<'a>) -> &'a Point { s.p }
fn put<'a>(h: &mut Holder<'a>, src: Holder<'a>) { *h = Holder { p: get(&src) }; }
fn main() {
    let mut owners = vec![];
    owners.push(Point { y: 0 });
    let other = Point { y: 1 };
    let mut v = Holder { p: &other };
    put(&mut v, Holder { p: &owners[0] });
    for _ in 0..1000 { owners.push(Point { y: 7 }); }
    std::process::exit(v.p.y);
}
