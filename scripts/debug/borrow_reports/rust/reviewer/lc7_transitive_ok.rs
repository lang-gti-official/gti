fn add<'a>(l: &mut Vec<&'a str>, t: &'a str) { l.push(t); }
fn outer<'a>(l: &mut Vec<&'a str>, t: &'a str) { add(l, t); }
fn main() {
    let s = String::from("ab");
    let mut l = vec![];
    outer(&mut l, &s);
    std::process::exit(if l[0].len() == 2 { 0 } else { 1 });
}
