#[allow(dead_code)]
struct Own<'a> { link: &'a i32, count: i32 }
#[allow(dead_code)]
enum Slot<'a> { None, Some(&'a i32) }
fn of<'a>(value: &'a i32) -> Slot<'a> { Slot::Some(value) }
fn held<'a>(own: &Own<'a>) -> Slot<'a> { let r = of(&own.count); r }
fn main() { let n = 1; held(&Own { link: &n, count: 1 }); }
