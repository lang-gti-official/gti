fn main() {
    let mut s = String::from("ab");
    let mut list: Vec<&str> = vec![];
    let mut push = |t| list.push(t);
    push(&s);
    s.push('x');
    std::process::exit(if list[0].len() == 2 { 0 } else { 1 });
}
