fn error_view() -> Result<i32, &'static str> {
    let owner = String::from("missing");
    Err(owner.as_str())
}
fn main() {
    let result = error_view();
    std::process::exit(if result == Err("missing") { 0 } else { 1 });
}
