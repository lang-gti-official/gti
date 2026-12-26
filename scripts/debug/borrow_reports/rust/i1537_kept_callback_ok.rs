use std::sync::Mutex;
#[allow(dead_code)]
struct State { text: String, count: i32 }
static KEPT: Mutex<Option<fn(&mut i32)>> = Mutex::new(None);
fn keep(f: fn(&mut i32)) { *KEPT.lock().unwrap() = Some(f); }
fn trigger(s: &mut i32) {
    let kept = *KEPT.lock().unwrap();
    if let Some(f) = kept { f(s) }
}
fn change(s: &mut i32) { *s = 1; }
fn main() {
    let mut s = State { text: String::from("a name"), count: 0 };
    keep(change);
    let v = s.text.as_str();
    trigger(&mut s.count);
    println!("{v}");
}
