fn main() {
    let mut list: Vec<&str> = vec![];
    let g: &mut dyn for<'a> FnMut(&'a str) = &mut |t| list.push(t);
    { let s = String::from("ab"); g(&s); }
    std::process::exit(if list[0].len() == 2 { 0 } else { 1 });
}
