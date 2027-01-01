type Add = Box<dyn for<'a> Fn(&mut Vec<&'a str>, &'a str)>;
fn add<'a>(l: &mut Vec<&'a str>, t: &'a str) { l.push(t); }
fn main() {
    let g: Add = Box::new(add);
    let s = String::from("ab");
    let mut l = vec![];
    g(&mut l, &s);
    std::process::exit(if l[0].len() == 2 { 0 } else { 1 });
}
