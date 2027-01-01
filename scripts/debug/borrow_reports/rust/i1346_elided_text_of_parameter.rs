struct Text<'a> { text: &'a str }
struct Entry<'a> { name: &'a str }
fn text_of<'p>(text: &'p Text<'_>) -> &'p str { text.text }
fn keep<'a>(out: &mut Vec<Entry<'a>>, text: Text<'a>) { out.push(Entry { name: text_of(&text) }); }
fn main() {
    let mut out = vec![];
    keep(&mut out, Text { text: "abc" });
    std::process::exit(if out[0].name.len() == 3 { 0 } else { 1 });
}
