use std::sync::Mutex;
fn main() {
    let owner = String::from("text");
    let mut names: Vec<&str> = vec![];
    names.push(&owner);
    let m = Mutex::new(names);
    let taken = owner;
    let guard = m.lock().unwrap();
    let same = guard[0] == "text";
    drop(guard);
    std::process::exit(if same { 0 } else { 1 });
}
