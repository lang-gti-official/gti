fn main() {
    let mut x = String::from("text");
    let y = String::from("other");
    let a = [x.as_str(), y.as_str()];
    let element = a[0];
    let part = &element[0..4];
    x = String::from("a new text");
    std::process::exit(if part == "text" { 0 } else { 1 });
}
