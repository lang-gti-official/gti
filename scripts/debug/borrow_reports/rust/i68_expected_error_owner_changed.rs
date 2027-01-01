fn error_view(text: &str) -> Result<i32, &str> { Err(text) }
fn main() {
    let mut owner = String::from("missing");
    let result = error_view(&owner);
    owner.clear();
    std::process::exit(if result == Err("missing") { 0 } else { 1 });
}
