fn main() {
    let text = String::from("abc");
    let p: (&str, i32) = (&text, 1);
    std::process::exit(if p.0.len() == 3 { 0 } else { 1 });
}
