#![allow(dead_code)]
struct Guard<'a> { owner: &'a mut i32 }
struct View<'a> { at: &'a i32 }
struct Record<'a> { items: Vec<View<'a>> }
fn f<'a>(s: &'a mut i32) -> Record<'a> {
    let v = Guard { owner: s };
    let mut w = Vec::new();
    w.push(View { at: &*v.owner });
    Record { items: w }
}
fn main() { let mut x = 7; let r = f(&mut x); std::process::exit(*r.items[0].at - 7); }
