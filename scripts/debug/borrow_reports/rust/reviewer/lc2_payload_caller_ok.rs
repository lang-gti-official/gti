#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
enum Opt<T> { None, Some(T) }
fn wrap<T>(v: T) -> Opt<T> { Opt::Some(v) }
fn main() {
    let outer = 0;
    let inner = 7;
    let mut keep = vec![];
    keep.push(wrap(View { value: &outer }));
    keep.push(wrap(View { value: &inner }));
    std::process::exit(match &keep[1] { Opt::Some(v) => v.get() - 7, Opt::None => 1 });
}
