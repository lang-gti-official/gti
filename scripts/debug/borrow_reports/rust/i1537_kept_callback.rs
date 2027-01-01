use std::sync::Mutex;
#[allow(dead_code)]
struct State { text: String, count: i32 }
static KEPT: Mutex<Option<fn(&mut State)>> = Mutex::new(None);
fn keep(f: fn(&mut State)) { *KEPT.lock().unwrap() = Some(f); }
fn trigger(s: &mut State) {
    let kept = *KEPT.lock().unwrap();
    if let Some(f) = kept { f(s) }
}
fn change(s: &mut State) { s.text = String::from("another name"); }
fn main() {
    let mut s = State { text: String::from("a name"), count: 0 };
    keep(change);
    let v = s.text.as_str();
    trigger(&mut s);
    println!("{v}");
}
