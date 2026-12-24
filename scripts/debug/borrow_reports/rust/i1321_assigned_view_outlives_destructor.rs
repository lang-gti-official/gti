struct View<'a> { value: &'a i32 }
struct Growing<'a> { values: &'a mut Vec<i32> }
impl Drop for Growing<'_> { fn drop(&mut self) { self.values.reserve(4096); } }
fn first<'a>(growing: Growing<'a>, out: &mut View<'a>) { *out = View { value: &growing.values[0] }; }
fn main() {
    let mut values = vec![0];
    let other = 1;
    let mut out = View { value: &other };
    first(Growing { values: &mut values }, &mut out);
    std::process::exit(*out.value);
}
