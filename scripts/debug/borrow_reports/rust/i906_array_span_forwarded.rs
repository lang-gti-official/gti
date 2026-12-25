fn add<'a>(list: &mut Vec<&'a str>, texts: &[&'a str]) { for t in texts { list.push(t); } }
fn forward<'a>(list: &mut Vec<&'a str>, texts: &[&'a str; 1]) { add(list, texts); }
fn main() {
    let mut list: Vec<&str> = vec![];
    let mut owner = String::from("text");
    let mut texts = [""; 1];
    texts[0] = &owner;
    forward(&mut list, &texts);
    owner.clear();
    std::process::exit(if list[0].len() == 4 { 0 } else { 1 });
}
