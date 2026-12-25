fn main() {
    let x = String::from("abcdef");
    let y = String::from("uvwxyz");
    let a: Vec<&str> = vec![&x, &y];
    let e = a[0];
    let r = &e[0..3];
    let taken = x;
    std::process::exit(if r == "abc" { 0 } else { 1 });
}
