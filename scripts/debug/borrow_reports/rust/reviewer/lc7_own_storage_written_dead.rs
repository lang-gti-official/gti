#![allow(unused)]
struct View<'a> { value: &'a i32 }
struct Flat<'a> { held: &'a i32, count: i32 }
impl<'a> Flat<'a> { fn own(&self) -> &i32 { &self.count } }
fn f<'a, 'b>(out: &mut View<'a>, p: &'a Flat<'b>) { *out = View { value: p.own() }; }
fn main() { let x = 5; let y = 6; let mut out = View { value: &y }; { let p = Flat { held: &x, count: 1 }; f(&mut out, &p); } std::process::exit(*out.value - 1); }
