struct Holder<'a> { r: &'a Vec<i32> }
fn main() {
    let mut x = vec![];
    x.push(0);
    let h = Holder { r: &x };
    let span = h.r.as_slice();
    x = vec![];
    std::process::exit(span[0]);
}
