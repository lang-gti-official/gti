struct Holder<'a> { r: &'a Vec<i32> }
fn first(h: Holder) -> i32 {
    let span = h.r.as_slice();
    span[0]
}
fn main() {
    let mut x = vec![];
    x.push(0);
    std::process::exit(first(Holder { r: &x }));
}
