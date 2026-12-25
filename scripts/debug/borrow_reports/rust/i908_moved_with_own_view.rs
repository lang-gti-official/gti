struct Both<'a> { name: String, list: Vec<&'a str> }
fn main() {
    let mut b = Both { name: String::from("text"), list: vec![] };
    b.list.push(&b.name);
    let c = b;
    std::process::exit(if c.list[0] == "text" { 0 } else { 1 });
}
