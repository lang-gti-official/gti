#[allow(dead_code)]
struct State { text: String, count: i32 }
fn change(s: &mut i32) { *s = 1; }
fn main() {
    let mut s = State { text: String::from("a name"), count: 0 };
    let hook: fn(&mut i32) = change;
    let v = s.text.as_str();
    hook(&mut s.count);
    println!("{v}");
}
