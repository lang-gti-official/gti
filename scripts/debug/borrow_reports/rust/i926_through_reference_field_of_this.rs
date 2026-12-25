struct Point { y: i32 }
#[derive(Clone, Copy)]
struct Holder<'a> { p: &'a Point }
struct Sink<'o, 'a> { out: &'o mut Holder<'a> }
impl<'o, 'a> Sink<'o, 'a> { fn put(&mut self, s: &'a Point) { *self.out = Holder { p: s }; } }
fn main() {
    let mut owners = vec![];
    owners.push(Point { y: 0 });
    let other = Point { y: 1 };
    let mut v = Holder { p: &other };
    { let mut k = Sink { out: &mut v }; k.put(&owners[0]); }
    for _ in 0..1000 { owners.push(Point { y: 7 }); }
    std::process::exit(v.p.y);
}
