#[allow(dead_code)]
struct State { text: String, count: i32 }
fn now(s: &mut i32, f: fn(&mut i32)) { f(s) }
fn change(s: &mut i32) { *s = 1; }
fn main() {
    let mut s = State { text: String::from("a name"), count: 0 };
    let v = s.text.as_str();
    now(&mut s.count, change);
    println!("{v}");
}
