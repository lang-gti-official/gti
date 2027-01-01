struct Holder<'a> { value: &'a str }
impl<'a> Holder<'a> { fn put(&mut self, input: &'a str) { self.value = input; } }
fn g<'a>(holder: &mut Holder<'a>, value: &'a str, depth: i32) {
    if depth == 0 { holder.put(value); return; }
    f(holder, value, depth);
}
fn f<'a>(holder: &mut Holder<'a>, value: &'a str, depth: i32) {
    let l = move |h: &mut Holder<'a>| g(h, value, depth - 1);
    let copy = l;
    copy(holder);
}
fn main() {
    let mut holder = Holder { value: "none" };
    {
        let owner = String::from("text");
        f(&mut holder, &owner, 1);
    }
    std::process::exit(if holder.value == "text" { 0 } else { 1 });
}
