enum Tok<'a> { Word(&'a str), End }
fn lex<'a>(source: &'a str) -> Vec<Tok<'a>> {
    let mut tokens = vec![];
    tokens.push(Tok::Word(source));
    tokens.push(Tok::End);
    tokens
}
fn lex_into<'a>(source: &'a str, tokens: &mut Vec<Tok<'a>>) { tokens.push(Tok::Word(source)); }
fn main() {
    let first = lex("abc");
    let mut second = vec![];
    lex_into("abc", &mut second);
    let text = String::from("owner");
    let mut third = vec![];
    third.push(Tok::Word(&text));
    std::process::exit((first.len() + second.len() + third.len()) as i32 - 4);
}
