struct Rule<'a> { name: &'a str }
#[derive(Default)]
struct Node<'a> { names: Vec<&'a str> }
impl<'a> Node<'a> {
    fn style(mut self, rule: Rule<'a>) -> Self { self.names.push(rule.name); self }
}
fn build(count: i32) -> Node<'static> {
    let mut root = Node::default();
    for _ in 0..count {
        let node = Node::default();
        root = node.style(Rule { name: "bold" });
    }
    root
}
fn main() { std::process::exit(build(1).names.len() as i32 - 1); }
