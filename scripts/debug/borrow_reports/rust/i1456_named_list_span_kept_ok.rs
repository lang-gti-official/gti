struct Spans<'a> { kept: Vec<&'a [&'a str]> }
impl<'a> Spans<'a> { fn keep(&mut self, texts: &'a [&'a str]) { self.kept.push(texts); } }
fn texts_of<'a>(text: &'a str) -> Vec<&'a str> { vec![text] }
fn main() {
    let owner = String::from("a text that is long enough to need the heap");
    let texts = texts_of(&owner);
    let mut s = Spans { kept: vec![] };
    s.keep(&texts);
    std::process::exit(s.kept[0][0].len() as i32 - 43);
}
