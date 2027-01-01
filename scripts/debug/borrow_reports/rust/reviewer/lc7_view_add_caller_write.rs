fn add<'a>(l: &mut Vec<&'a str>, t: &'a str) { l.push(t); }
fn main() { let mut s = String::from("ab"); let mut l = vec![]; add(&mut l, &s); s.push_str("x"); std::process::exit(if l[0].len() == 2 { 0 } else { 1 }); }
