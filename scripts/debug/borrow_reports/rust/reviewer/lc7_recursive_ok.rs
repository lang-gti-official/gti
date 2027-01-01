fn rec<'a>(l: &mut Vec<&'a str>, t: &'a str, n: i32) { if n > 0 { rec(l, t, n - 1); } else { l.push(t); } }
fn main() {
    let s = String::from("ab");
    let mut l = vec![];
    rec(&mut l, &s, 3);
    std::process::exit(if l[0].len() == 2 { 0 } else { 1 });
}
