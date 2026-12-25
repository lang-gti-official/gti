fn main() {
    let mut list: Vec<&str> = vec![];
    let mut push = |t| list.push(t);
    { let s = String::from("ab"); push(&s); }
    std::process::exit(if list[0].len() == 2 { 0 } else { 1 });
}
