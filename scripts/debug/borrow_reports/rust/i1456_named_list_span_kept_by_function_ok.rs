struct Spans<'a> { kept: Vec<&'a [&'a str]> }
fn keep_in<'a>(spans: &mut Spans<'a>, texts: &'a [&'a str]) { spans.kept.push(texts); }
fn texts_of<'a>(text: &'a str) -> Vec<&'a str> { vec![text] }
fn main() {
    let owner = String::from("a text that is long enough to need the heap");
    let texts = texts_of(&owner);
    let mut s = Spans { kept: vec![] };
    keep_in(&mut s, &texts);
    std::process::exit(s.kept[0][0].len() as i32 - 43);
}
