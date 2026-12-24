#![allow(dead_code)]
#[derive(Clone, Copy)]
struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
enum Opt<T> { None, Some(T) }
fn wrap<T>(v: T) -> Opt<T> { Opt::Some(v) }
fn main() {
    let outer = 0;
    let mut keep = vec![];
    keep.push(wrap(View { value: &outer }));
    { let inner = 7; keep.push(wrap(View { value: &inner })); }
    std::process::exit(match &keep[1] { Opt::Some(v) => v.get(), Opt::None => 0 });
}
