#[derive(Clone, Copy)]
struct Keep<'a> { v: &'a Vec<i32> }
struct Pack<'a> { inner: Keep<'a> }
fn main() {
    let mut data = vec![0];
    let pack = Pack { inner: Keep { v: &data } };
    data.clear();
    std::process::exit(pack.inner.v.len() as i32 - 1);
}
