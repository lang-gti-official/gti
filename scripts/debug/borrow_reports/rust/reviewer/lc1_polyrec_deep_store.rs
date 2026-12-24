#![allow(dead_code)]
#[derive(Clone, Copy)]
struct Ref<'a> { r: &'a i32 }
impl<'a> Ref<'a> { fn get(&self) -> i32 { *self.r } }
struct Two<T> { a: T, b: T }
struct Node<T> { item: T, next: Option<Box<dyn std::any::Any>>, deep: Option<Box<Two<T>>> }
fn grow(n: &mut Node<Ref>) {
    let local = 7;
    n.deep = Some(Box::new(Two { a: Ref { r: &local }, b: Ref { r: &local } }));
}
fn main() { let x = 0; let mut n = Node { item: Ref { r: &x }, next: None, deep: None }; grow(&mut n); std::process::exit(n.item.get()); }
