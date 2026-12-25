fn error_view(text: &str) -> Result<i32, &str> { Err(text) }
fn main() {
    let owner = String::from("missing");
    let result = error_view(&owner);
    std::process::exit(if result == Err("missing") { 0 } else { 1 });
}
