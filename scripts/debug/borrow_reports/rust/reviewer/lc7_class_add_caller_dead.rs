#[derive(Clone, Copy)]
struct Ref<'a> { r: &'a i32 }
impl<'a> Ref<'a> { fn get(&self) -> i32 { *self.r } }
fn add<'a>(list: &mut Vec<Ref<'a>>, x: &'a i32) { list.push(Ref { r: x }); }
fn main() { let mut l = vec![]; { let x = 7; add(&mut l, &x); } std::process::exit(l[0].get()); }
