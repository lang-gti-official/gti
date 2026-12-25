struct View<'a> { value: &'a i32 }
struct Growing<'a> { values: &'a mut Vec<i32> }
impl Drop for Growing<'_> { fn drop(&mut self) { self.values.reserve(4096); } }
fn first<'a>(growing: Growing<'a>) -> View<'a> { View { value: &growing.values[0] } }
fn main() {
    let mut values = vec![0];
    let view = first(Growing { values: &mut values });
    std::process::exit(*view.value);
}
