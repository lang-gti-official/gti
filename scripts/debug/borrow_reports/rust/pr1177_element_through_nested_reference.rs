#[derive(Clone, Copy)]
struct Keep<'a> { v: &'a Vec<i32> }
struct Pack<'a> { inner: Keep<'a> }
fn main() {
    let mut data = vec![0];
    let pack = Pack { inner: Keep { v: &data } };
    let keep = Keep { v: pack.inner.v };
    let element = &keep.v[0];
    data = vec![];
    std::process::exit(*element);
}
