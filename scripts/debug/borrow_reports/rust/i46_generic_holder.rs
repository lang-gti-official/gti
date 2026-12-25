fn main() {
    let mut text = String::from("abc");
    let p: (&str, i32) = (&text, 1);
    text.clear();
    std::process::exit(if p.0.len() == 3 { 0 } else { 1 });
}
