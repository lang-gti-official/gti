#[derive(Clone, Copy)]
struct Ref<'a> { r: &'a i32 }
impl<'a> Ref<'a> { fn get(&self) -> i32 { *self.r } }
struct Node<T> { item: T, next: Vec<Node<T>> }
impl<T> Node<T> { fn new(item: T) -> Self { Node { item, next: vec![] } } }
fn grow(n: &mut Node<Ref>) {
    let local = 7;
    n.next.push(Node::new(Ref { r: &local }));
}
fn main() {
    let x = 0;
    let mut n = Node::new(Ref { r: &x });
    grow(&mut n);
    std::process::exit(n.next[0].item.get() - 7);
}
