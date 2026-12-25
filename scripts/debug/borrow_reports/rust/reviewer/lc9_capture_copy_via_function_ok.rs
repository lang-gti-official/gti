fn main() {
    let mut list: Vec<String> = vec![];
    {
        let mut push = |t: &str| list.push(t.to_string());
        let g: &mut dyn FnMut(&str) = &mut push;
        let s = String::from("ab");
        g(&s);
    }
    std::process::exit(if list[0].len() == 2 { 0 } else { 1 });
}
