use std::sync::Mutex;
static KEPT: Mutex<Vec<&'static str>> = Mutex::new(Vec::new());
fn fill() {
    let owner = String::from("text");
    let mut names: Vec<&str> = vec![];
    names.push(&owner);
    std::mem::swap(&mut *KEPT.lock().unwrap(), &mut names);
}
fn main() {
    fill();
    std::process::exit(if KEPT.lock().unwrap()[0] == "text" { 0 } else { 1 });
}
