fn tag(s: &str) -> &str { if s.is_empty() { return "empty"; } "full" }
fn call<'a>(pointer: fn(&str) -> &str, text: &'a str) -> &'a str { pointer(text) }
fn main() {
    let named: fn(&str) -> &str = tag;
    let lambda: fn(&str) -> &str = |s| if s.is_empty() { "none" } else { "some" };
    let owner = String::from("owned");
    let first = named(owner.as_str());
    let second = lambda(owner.as_str());
    println!("{}\n{}\n{}\n{}", first, second, call(named, ""), call(lambda, owner.as_str()));
}
