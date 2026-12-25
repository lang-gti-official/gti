struct Both<'a> { name: String, list: Vec<&'a str> }
fn main() {
    let other = String::from("text");
    let mut b = Both { name: String::from("text"), list: vec![] };
    b.list.push(&other);
    let mut c = b;
    c.name.clear();
    std::process::exit(if c.list[0] == "text" { 0 } else { 1 });
}
