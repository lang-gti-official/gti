enum Two<'a> { None, Both(&'a i32, &'a i32) }
fn read(two: &Two) -> i32 {
    match two {
        Two::None => 0,
        Two::Both(_, right) => **right,
    }
}
struct Own<'a> { link: &'a i32, count: i32 }
impl<'a> Own<'a> {
    fn new(link: &'a i32) -> Self { Own { link, count: 3 } }
}
fn make<'a>(own: &Own<'a>) -> Two<'a> { Two::Both(own.link, &own.count) }
fn main() {
    let n = 3;
    let mut out: Vec<Two> = Vec::new();
    {
        let own = Own::new(&n);
        out.push(make(&own));
    }
    std::process::exit(read(&out[0]) - 3);
}
