struct Words<'a, 'b> { number: &'a i32, all: Vec<&'b str> }
fn main() {
    let number = 1;
    let mut text = String::from("a text that is too long to be stored inline");
    let words = Words { number: &number, all: vec![&text] };
    let seen = words.all[0];
    let result = if seen.starts_with("a t") { 0 } else { 1 };
    text = String::from("another text that is just as long as that one");
    std::process::exit(result);
}
