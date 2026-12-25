struct Holder<'a> { r: &'a Vec<i32> }
fn main() {
    let mut x = vec![];
    x.push(0);
    let h = Holder { r: &x };
    let mut it = h.r.iter();
    x.clear();
    std::process::exit(*it.next().unwrap());
}
