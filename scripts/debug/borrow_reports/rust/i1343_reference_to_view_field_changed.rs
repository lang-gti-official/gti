struct Text<'a> { text: &'a str }
fn text_of<'p, 'a>(p: &'p Text<'a>) -> &'p &'a str { &p.text }
fn main() {
    let mut x = Text { text: "abc" };
    let t = text_of(&x);
    x = Text { text: "abcd" };
    std::process::exit(if t.len() == 3 { 0 } else { 1 });
}
