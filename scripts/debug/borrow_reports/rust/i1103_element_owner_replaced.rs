fn main() {
    let mut x = String::from("abcdef");
    let y = String::from("uvwxyz");
    let a: [&str; 2] = [&x, &y];
    let e = a[0];
    let r = &e[0..3];
    x = String::from("a new text");
    std::process::exit(if r == "abc" { 0 } else { 1 });
}
