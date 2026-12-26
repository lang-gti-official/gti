#[derive(Clone, Copy)]
struct Name<'a> { text: &'a str }
fn main() {
    let mut owner = String::from("abc");
    let mut list = vec![Name { text: &owner }];
    let first = &list[0];
    let copy = *first;
    list.clear();
    owner = String::from("another text");
    std::process::exit(copy.text.len() as i32 - 3);
}
