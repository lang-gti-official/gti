use std::sync::Mutex;
fn make() -> Mutex<Vec<&'static str>> {
    let owner = String::from("text");
    let mut names: Vec<&str> = vec![];
    names.push(&owner);
    Mutex::new(names)
}
fn main() {
    let m = make();
    let guard = m.lock().unwrap();
    std::process::exit(if guard[0] == "text" { 0 } else { 1 });
}
