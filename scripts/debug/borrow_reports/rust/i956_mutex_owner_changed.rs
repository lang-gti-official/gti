use std::sync::Mutex;
fn main() {
    let mut owner = String::from("text");
    let mut names: Vec<&str> = vec![];
    names.push(&owner);
    let m = Mutex::new(names);
    owner = String::from("a new text");
    let guard = m.lock().unwrap();
    let same = guard[0] == "text";
    drop(guard);
    std::process::exit(if same { 0 } else { 1 });
}
