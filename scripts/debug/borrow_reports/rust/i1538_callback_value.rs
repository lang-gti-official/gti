#[allow(dead_code)]
struct State { text: String, count: i32 }
fn change(s: &mut State) { s.text = String::from("another name"); }
fn main() {
    let mut s = State { text: String::from("a name"), count: 0 };
    let hook: fn(&mut State) = change;
    let v = s.text.as_str();
    hook(&mut s);
    println!("{v}");
}
