#[allow(dead_code)]
struct State { text: String, count: i32 }
fn now(s: &mut State, f: fn(&mut State)) { f(s) }
fn change(s: &mut State) { s.text = String::from("another name"); }
fn main() {
    let mut s = State { text: String::from("a name"), count: 0 };
    let v = s.text.as_str();
    now(&mut s, change);
    println!("{v}");
}
