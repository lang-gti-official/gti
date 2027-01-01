fn keep<'a>(target: *mut &'a str, text: &'a str) { unsafe { *target = text; } }
fn main() {
    let owner = String::from("text");
    let mut kept = "none";
    keep(&mut kept, &owner);
    std::process::exit(if kept == "text" { 0 } else { 1 });
}
