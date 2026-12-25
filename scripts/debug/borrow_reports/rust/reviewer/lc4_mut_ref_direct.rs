struct View<'a> { value: &'a i32 }
impl<'a> View<'a> { fn get(&self) -> i32 { *self.value } }
fn overwrite<'a>(dst: &mut View<'a>, src: View<'a>) { *dst = src; }
fn main() { let o = 0; let mut lo = View { value: &o }; { let i = 7; overwrite(&mut lo, View { value: &i }); } std::process::exit(lo.get()); }
