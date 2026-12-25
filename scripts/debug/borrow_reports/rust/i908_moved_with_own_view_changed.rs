struct Both<'a> { name: String, list: Vec<&'a str> }
fn main() {
    let mut b = Both { name: String::from("text"), list: vec![] };
    b.list.push(&b.name);
    let mut c = b;
    c.name.clear();
    std::process::exit(if c.list[0] == "text" { 0 } else { 1 });
}
