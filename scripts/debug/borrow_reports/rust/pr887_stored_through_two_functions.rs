fn add<'a>(list: &mut Vec<&'a str>, texts: &[&'a str]) { for text in texts { list.push(text); } }
fn forward<'a>(list: &mut Vec<&'a str>, texts: &Vec<&'a str>) { add(list, texts); }
fn main() {
    let mut owner = String::from("text");
    let mut list = vec![];
    let mut texts = vec![];
    texts.push(owner.as_str());
    forward(&mut list, &texts);
    owner = String::from("a new text");
    std::process::exit(if list[0] == "text" { 0 } else { 1 });
}
