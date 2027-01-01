struct Holder<'a> { r: &'a String }
impl<'a> Holder<'a> { fn get(&self) -> &'a String { self.r } }
fn main() {
    let x = String::from("ab");
    let y = String::from("cd");
    let a = [Holder { r: &x }, Holder { r: &y }];
    std::process::exit(a[0].get().len() as i32 - 2);
}
