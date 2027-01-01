fn f(s: &String) -> &'static str { s.as_str() }
fn main() {
    let s = String::from("abc");
    std::process::exit(if f(&s).len() == 3 { 0 } else { 1 });
}
