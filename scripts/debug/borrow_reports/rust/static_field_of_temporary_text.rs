use std::sync::LazyLock;
fn same<'a>(s: &'a str) -> &'a str { s }
static S: LazyLock<&'static str> = LazyLock::new(|| same(String::from("some text").as_str()));
fn main() { println!("{}", *S); }
