use std::sync::LazyLock;
fn same<'a>(s: &'a str) -> &'a str { s }
static S: LazyLock<&'static str> = LazyLock::new(|| same("some text"));
fn main() { println!("{}", *S); }
