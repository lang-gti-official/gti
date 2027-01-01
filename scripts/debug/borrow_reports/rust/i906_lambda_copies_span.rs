fn add<'a>(list: &mut Vec<&'a str>, texts: &[&'a str]) { for t in texts { list.push(t); } }
fn main() {
    let mut list: Vec<&str> = vec![];
    let mut source: Vec<&str> = vec![];
    let mut owner = String::from("text");
    source.push(&owner);
    let mut store = || add(&mut list, &source);
    store();
    owner.clear();
    std::process::exit(if list[0].len() == 4 { 0 } else { 1 });
}
