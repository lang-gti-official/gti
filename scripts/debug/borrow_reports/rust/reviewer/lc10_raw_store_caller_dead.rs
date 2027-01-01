fn keep<'a>(target: *mut &'a str, text: &'a str) { unsafe { *target = text; } }
fn main() {
    let mut kept = "none";
    { let owner = String::from("text"); keep(&mut kept, &owner); }
    std::process::exit(if kept == "text" { 0 } else { 1 });
}
