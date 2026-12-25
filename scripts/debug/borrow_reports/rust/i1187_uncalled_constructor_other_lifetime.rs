#![allow(dead_code)]
struct Plain<'a> { value: &'a i32 }
struct Index<'a> { items: Vec<Plain<'a>> }
impl<'a> Index<'a> {
    fn new<'b>(x: &'b i32) -> Self { let mut items: Vec<Plain<'a>> = vec![]; items.push(Plain { value: x }); Index { items } }
}
fn main() {}
