struct View<'a> { value: &'a i32 }
struct Growing<'a> { values: &'a mut Vec<i32> }
impl Drop for Growing<'_> { fn drop(&mut self) { self.values.reserve(4096); } }
fn first<'a>(growing: Growing<'a>, out: &mut Vec<View<'a>>) {
    let view = View { value: &growing.values[0] };
    out.push(view);
}
fn main() {
    let mut values = vec![0];
    let mut out = vec![];
    first(Growing { values: &mut values }, &mut out);
    std::process::exit(*out[0].value);
}
