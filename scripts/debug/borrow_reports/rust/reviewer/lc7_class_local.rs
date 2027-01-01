#![allow(dead_code)]
#[derive(Clone, Copy)]
struct Ref<'a> { r: &'a i32 }
impl<'a> Ref<'a> { fn get(&self) -> i32 { *self.r } }
fn bad(list: &mut Vec<Ref>) { let local = 1; list.push(Ref { r: &local }); }
fn main() {}
