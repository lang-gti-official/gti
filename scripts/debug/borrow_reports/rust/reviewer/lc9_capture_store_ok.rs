fn main() {
    let s = String::from("ab");
    let mut list: Vec<&str> = vec![];
    let mut push = |t| list.push(t);
    push(&s);
    std::process::exit(if list[0].len() == 2 { 0 } else { 1 });
}
