struct Holder<'a> { r: &'a Vec<i32> }
fn main() {
    let mut x = vec![];
    x.push(0);
    let span = Holder { r: &x }.r.as_slice();
    std::process::exit(span[0]);
}
