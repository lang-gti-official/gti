use std::sync::Mutex;
static KEPT: Mutex<Vec<&'static str>> = Mutex::new(Vec::new());
fn main() {
    let mut list: Vec<&'static str> = vec![];
    list.push("text");
    *KEPT.lock().unwrap() = list;
    std::process::exit(if KEPT.lock().unwrap()[0] == "text" { 0 } else { 1 });
}
