use std::sync::Mutex;
static KEPT: Mutex<Vec<&'static str>> = Mutex::new(Vec::new());
fn fill() {
    let owner = String::from("text");
    let mut list: Vec<&str> = vec![];
    list.push(&owner);
    *KEPT.lock().unwrap() = list;
}
fn main() {
    fill();
    std::process::exit(if KEPT.lock().unwrap()[0] == "text" { 0 } else { 1 });
}
