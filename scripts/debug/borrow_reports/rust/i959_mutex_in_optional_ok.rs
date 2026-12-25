use std::sync::Mutex;
fn main() {
    let owner = String::from("text");
    let mut names: Vec<&str> = vec![];
    names.push(&owner);
    let slot = Some(Mutex::new(names));
    let same = slot.as_ref().unwrap().lock().unwrap()[0] == "text";
    std::process::exit(if same { 0 } else { 1 });
}
