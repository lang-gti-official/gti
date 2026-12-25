struct Text<'a> { text: &'a str }
fn text_of<'p, 'a>(p: &'p Text<'a>) -> &'p &'a str { &p.text }
fn main() {
    let x = Text { text: "abc" };
    std::process::exit(if text_of(&x).len() == 3 { 0 } else { 1 });
}
