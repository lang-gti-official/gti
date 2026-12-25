fn main() {
    let x = String::from("ab");
    let y = String::from("cd");
    let a: [&str; 2] = [&x, &y];
    std::process::exit(a[0][0..1].len() as i32 - 1);
}
