struct Box_<'a> { a: [&'a str; 2] }
fn main() {
    let mut x = String::from("text");
    let y = String::from("other");
    let mut b = Box_ { a: ["", ""] };
    b.a[0] = &x;
    b.a[1] = &y;
    let element = b.a[0];
    let part = &element[0..4];
    x = String::from("a new text");
    std::process::exit(if part == "text" { 0 } else { 1 });
}
