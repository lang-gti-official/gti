struct View<'a> { value: &'a i32 }
struct Growing<'a> { values: &'a mut Vec<i32> }
impl Drop for Growing<'_> { fn drop(&mut self) { self.values.reserve(4096); } }
fn first<'a>(data: &'a mut Vec<i32>) -> View<'a> {
    let growing = Growing { values: data };
    let view = View { value: &growing.values[0] };
    view
}
fn main() {
    let mut values = vec![0];
    let view = first(&mut values);
    std::process::exit(*view.value);
}
